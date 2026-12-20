#ifndef _WIN32
#error "XAudio2 can only be built on Windows."
#endif

#include <algorithm>
#include "util/logs.hpp"
#include "Emu/Audio/audio_device_enumerator.h"
#include "Utilities/StrUtil.h"

#include "XAudio2Backend.h"
#include <Windows.h>
#include <system_error>
#include <chrono>

#ifndef XAUDIO2_USE_DEFAULT_PROCESSOR
#define XAUDIO2_USE_DEFAULT_PROCESSOR XAUDIO2_DEFAULT_PROCESSOR
#endif

LOG_CHANNEL(XAudio);

template <>
void fmt_class_string<ERole>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](auto value)
	{
		switch (value)
		{
		case eConsole: return "eConsole";
		case eMultimedia: return "eMultimedia";
		case eCommunications: return "eCommunications";
		case ERole_enum_count: return unknown;
		}

		return unknown;
	});
}

template <>
void fmt_class_string<EDataFlow>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](auto value)
	{
		switch (value)
		{
		case eRender: return "eRender";
		case eCapture: return "eCapture";
		case eAll: return "eAll";
		case EDataFlow_enum_count: return unknown;
		}

		return unknown;
	});
}

XAudio2Backend::XAudio2Backend()
	: AudioBackend()
{
	Microsoft::WRL::ComPtr<IXAudio2> instance{};
	Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator{};

	// In order to prevent errors on CreateMasteringVoice, apparently we need CoInitializeEx according to:
	// https://docs.microsoft.com/en-us/windows/win32/api/xaudio2fx/nf-xaudio2fx-xaudio2createvolumemeter
	if (HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); SUCCEEDED(hr))
	{
		m_com_init_success = true;
	}

	if (HRESULT hr = XAudio2Create(&instance, 0, XAUDIO2_USE_DEFAULT_PROCESSOR); FAILED(hr))
	{
		XAudio.error("XAudio2Create() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
		return;
	}

	if (HRESULT hr = instance->RegisterForCallbacks(this); FAILED(hr))
	{
		// Some error recovery functionality will be lost, but otherwise backend is operational
		XAudio.error("RegisterForCallbacks() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
	}

#ifndef RPCS3_UWP
	// Try to register a listener for device changes
	// (UWP apps can't create MMDeviceEnumerator; XAudio2 follows the default device there by itself)
	if (HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator)); FAILED(hr))
	{
		XAudio.error("CoCreateInstance() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
		return;
	}
#endif

	// All succeeded, "commit"
	m_xaudio2_instance = std::move(instance);
	m_device_enumerator = std::move(enumerator);
}

XAudio2Backend::~XAudio2Backend()
{
	Close();

	if (m_device_enumerator != nullptr)
	{
		m_device_enumerator->UnregisterEndpointNotificationCallback(this);
		m_device_enumerator = nullptr;
	}

	if (m_xaudio2_instance != nullptr)
	{
		m_xaudio2_instance->StopEngine();
		m_xaudio2_instance = nullptr;
	}

	if (m_com_init_success)
	{
		CoUninitialize();
	}
}

bool XAudio2Backend::Initialized()
{
	return m_xaudio2_instance != nullptr;
}

bool XAudio2Backend::Operational()
{
	const bool ready = m_source_voice != nullptr && !m_reset_req.observe();
#ifdef RPCS3_UWP
	// The mixer thread, not the XAudio processing callback, samples the
	// engine-wide dropout count at a low rate. A full PCM queue alone
	// cannot establish whether the host output actually glitched.
	if (ready && m_xaudio2_instance)
	{
		const auto now = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
		auto next = m_next_perf_query.load(std::memory_order_relaxed);
		if (now >= next && m_next_perf_query.compare_exchange_strong(next, now + 2000, std::memory_order_relaxed))
		{
			XAUDIO2_PERFORMANCE_DATA data{};
			m_xaudio2_instance->GetPerformanceData(&data);
			const u32 previous = m_last_engine_glitches.exchange(data.GlitchesSinceEngineStarted, std::memory_order_relaxed);
			const u32 count = data.GlitchesSinceEngineStarted >= previous ? data.GlitchesSinceEngineStarted - previous : data.GlitchesSinceEngineStarted;
			uwp_audio::totals.engine_glitches.fetch_add(count, std::memory_order_relaxed);
			uwp_audio::totals.engine_queries.fetch_add(1, std::memory_order_relaxed);
		}
	}
#endif
	return ready;
}

bool XAudio2Backend::DefaultDeviceChanged()
{
	std::lock_guard lock{m_state_cb_mutex};
	return !m_reset_req.observe() && m_default_dev_changed;
}

void XAudio2Backend::Play()
{
	std::lock_guard lock(m_cb_mutex);
	if (m_source_voice == nullptr)
	{
		XAudio.error("Play() called uninitialized");
		return;
	}

	if (m_playing) return;

#ifdef RPCS3_UWP
	if (m_voice_suspended)
	{
		if (FAILED(m_source_voice->Start()))
		{
			m_reset_req = true;
			return;
		}
		m_voice_suspended = false;
	}
#endif
	m_playing = true;
}

#ifdef RPCS3_UWP
void XAudio2Backend::SuspendPlayback()
{
	std::lock_guard lock(m_cb_mutex);
	if (!m_source_voice || !m_playing) return;

	m_timing.reset();
	// Stop preserves the current sample cursor and all submitted slots.
	// OnBufferEnd still owns each slot until playback actually finishes.
	m_playing = false;
	if (FAILED(m_source_voice->Stop()))
	{
		m_reset_req = true;
		return;
	}
	m_voice_suspended = true;
}
#endif

void XAudio2Backend::CloseUnlocked()
{
	if (m_source_voice != nullptr)
	{
		if (HRESULT hr = m_source_voice->Stop(); FAILED(hr))
		{
			XAudio.error("Stop() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
		}

		m_source_voice->DestroyVoice();
#ifdef RPCS3_UWP
		m_voice_suspended = false;
		m_slots.reset();
		m_timing.reset();
		m_edges = {};
#endif
		m_source_voice = nullptr;
	}

	if (m_master_voice != nullptr)
	{
		m_master_voice->DestroyVoice();
		m_master_voice = nullptr;
	}

	if (m_device_enumerator != nullptr)
	{
		m_device_enumerator->UnregisterEndpointNotificationCallback(this);
	}

	m_playing = false;
	m_last_sample.fill(0);

	std::lock_guard lock(m_state_cb_mutex);
	m_default_dev_changed = false;
	m_current_device.clear();
}

void XAudio2Backend::Close()
{
	std::lock_guard lock(m_cb_mutex);
	CloseUnlocked();
}

void XAudio2Backend::Pause()
{
	{
		std::lock_guard lock(m_cb_mutex);
		if (m_source_voice == nullptr)
		{
			XAudio.error("Pause() called uninitialized");
			return;
		}

#ifdef RPCS3_UWP
		if (!m_playing && !m_voice_suspended) return;
#else
		if (!m_playing) return;
#endif
		m_playing = false;
		m_last_sample.fill(0);
#ifdef RPCS3_UWP
		m_timing.reset();
		m_edges = {};
#endif
	}

	if (HRESULT hr = m_source_voice->FlushSourceBuffers(); FAILED(hr))
	{
		XAudio.error("FlushSourceBuffers() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
	}
}

bool XAudio2Backend::Open(std::string_view dev_id, AudioFreq freq, AudioSampleSize sample_size, AudioChannelCnt ch_cnt, audio_channel_layout layout)
{
	if (!Initialized())
	{
		XAudio.error("Open() called uninitialized");
		return false;
	}

	std::lock_guard lock(m_cb_mutex);
	CloseUnlocked();

	const bool use_default_device = dev_id.empty() || dev_id == audio_device_enumerator::DEFAULT_DEV_ID;
	std::string selected_dev_id{};

	if (use_default_device && m_device_enumerator != nullptr)
	{
		Microsoft::WRL::ComPtr<IMMDevice> default_dev{};
		if (HRESULT hr = m_device_enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &default_dev); FAILED(hr))
		{
			XAudio.error("GetDefaultAudioEndpoint() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
			return false;
		}

		LPWSTR default_id{};
		if (HRESULT hr = default_dev->GetId(&default_id); FAILED(hr))
		{
			XAudio.error("GetId() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
			return false;
		}

		selected_dev_id = wchar_to_utf8(std::wstring_view{default_id});
		CoTaskMemFree(default_id);
		if (selected_dev_id.empty())
		{
			XAudio.error("Default device id is empty");
			return false;
		}
	}

	if (HRESULT hr = m_xaudio2_instance->CreateMasteringVoice(&m_master_voice, 0, 0, 0, selected_dev_id.empty() && use_default_device ? nullptr : utf8_to_wchar(use_default_device ? selected_dev_id : dev_id).c_str()); FAILED(hr))
	{
		XAudio.error("CreateMasteringVoice() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
		m_master_voice = nullptr;
		return false;
	}

	XAUDIO2_VOICE_DETAILS vd{};
	m_master_voice->GetVoiceDetails(&vd);

	if (vd.InputChannels == 0)
	{
		XAudio.error("Channel count 0 is invalid");
		CloseUnlocked();
		return false;
	}

	XAudio.notice("Channel count is %d", vd.InputChannels);

	m_sampling_rate = freq;
	m_sample_size = sample_size;

	setup_channel_layout(static_cast<u32>(ch_cnt), vd.InputChannels, layout, XAudio);

	WAVEFORMATEX waveformatex{};
	waveformatex.wFormatTag = get_convert_to_s16() ? WAVE_FORMAT_PCM : WAVE_FORMAT_IEEE_FLOAT;
	waveformatex.nChannels = get_channels();
	waveformatex.nSamplesPerSec = get_sampling_rate();
	waveformatex.nAvgBytesPerSec = static_cast<DWORD>(get_sampling_rate() * get_channels() * get_sample_size());
	waveformatex.nBlockAlign = get_channels() * get_sample_size();
	waveformatex.wBitsPerSample = get_sample_size() * 8;
	waveformatex.cbSize = 0;

	auto create_source = [&](const WAVEFORMATEX* format)
	{
		return m_xaudio2_instance->CreateSourceVoice(&m_source_voice, format, 0, XAUDIO2_DEFAULT_FREQ_RATIO, this);
	};
	HRESULT source_result = E_FAIL;
#ifdef RPCS3_UWP
	// Plain WAVEFORMATEX leaves the >2-channel layout up to the device.
	// Set speaker positions explicitly and preserve the legacy fallback.
	if (const auto mask = uwp_audio::speaker_mask(waveformatex.nChannels))
	{
		WAVEFORMATEXTENSIBLE fmt{};
		fmt.Format = waveformatex;
		fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
		fmt.Format.cbSize = sizeof(fmt) - sizeof(fmt.Format);
		fmt.Samples.wValidBitsPerSample = waveformatex.wBitsPerSample;
		fmt.dwChannelMask = mask;
		fmt.SubFormat = GUID{waveformatex.wFormatTag, 0, 0x10, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
		source_result = create_source(&fmt.Format);
	}
#endif
	if (FAILED(source_result))
		source_result = create_source(&waveformatex);
	if (const HRESULT hr = source_result; FAILED(hr))
	{
		XAudio.error("CreateSourceVoice() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
		CloseUnlocked();
		return false;
	}

	if (HRESULT hr = m_source_voice->Start(); FAILED(hr))
	{
		XAudio.error("Start() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
		CloseUnlocked();
		return false;
	}

	if (HRESULT hr = m_device_enumerator ? m_device_enumerator->RegisterEndpointNotificationCallback(this) : S_OK; FAILED(hr))
	{
		XAudio.error("RegisterEndpointNotificationCallback() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
		CloseUnlocked();
		return false;
	}

	if (HRESULT hr = m_source_voice->SetVolume(1.0f); FAILED(hr))
	{
		XAudio.error("SetVolume() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
	}

	const auto capacity = get_sampling_rate() * get_sample_size() * get_channels() * INTERNAL_BUF_SIZE_MS / 1000;
#ifdef RPCS3_UWP
	m_data_buf.resize(capacity * uwp_audio::slot_pool::count);
#else
	m_data_buf.resize(capacity);
#endif

	if (use_default_device)
	{
		m_current_device = selected_dev_id;
	}

	return true;
}

f64 XAudio2Backend::GetCallbackFrameLen()
{
	constexpr f64 _10ms = 0.01;

	if (m_xaudio2_instance == nullptr)
	{
		XAudio.error("GetCallbackFrameLen() called uninitialized");
		return _10ms;
	}

	Microsoft::WRL::ComPtr<IXAudio2Extension> xaudio_ext{};
	f64 min_latency{};

	if (HRESULT hr = m_xaudio2_instance.As(&xaudio_ext); FAILED(hr))
	{
		XAudio.error("QueryInterface() failed: %s (0x%08x)", std::system_category().message(hr), static_cast<u32>(hr));
	}
	else
	{
		u32 samples_per_q = 0, freq = 0;
		xaudio_ext->GetProcessingQuantum(&samples_per_q, &freq);

		if (freq)
		{
			min_latency = static_cast<f64>(samples_per_q) / freq;
		}
	}

	return std::max<f64>(min_latency, _10ms); // 10ms is the minimum for XAudio
}

void XAudio2Backend::OnVoiceProcessingPassStart(UINT32 BytesRequired) noexcept
{
	std::unique_lock lock(m_cb_mutex, std::defer_lock);
#ifdef RPCS3_UWP
	if (!BytesRequired || m_reset_req.observe()) return;
	const auto entry = uwp_device_timing::now();
	uwp_device_timing::requests.fetch_add(1, std::memory_order_relaxed);
	if (!lock.try_lock_for(std::chrono::microseconds{50}))
	{
		// This may be a control transition rather than a dropout. Report
		// it separately; do not claim that the device consumed silence.
		++uwp_audio::totals.callback_lock_misses;
		return;
	}
	if (m_write_callback && m_playing)
#else
	if (BytesRequired && !m_reset_req.observe() && lock.try_lock_for(std::chrono::microseconds{50}) && m_write_callback && m_playing)
#endif
	{
#ifdef RPCS3_UWP
		const auto capacity = m_data_buf.size() / uwp_audio::slot_pool::count;
		const u32 stride = get_sample_size() * get_channels();
		if (BytesRequired > capacity || !stride || BytesRequired % stride)
		{
			++uwp_audio::totals.rejected;
			return;
		}
		const auto index = m_slots.claim();
		if (index == uwp_audio::slot_pool::count)
		{
			++uwp_audio::totals.rejected;
			return;
		}
		u8* data = m_data_buf.data() + index * capacity;
		const u32 requested = BytesRequired / stride;
		const u32 supplied = std::min(m_write_callback(BytesRequired, data), BytesRequired) / stride;
		if (get_convert_to_s16())
			m_edges.finish<s16>(data, m_last_sample.data(), get_channels(), get_sampling_rate(), requested, supplied);
		else
			m_edges.finish<f32>(data, m_last_sample.data(), get_channels(), get_sampling_rate(), requested, supplied);

		// The voice owns the data after SubmitSourceBuffer. Compute the
		// level now, then publish the counts only for accepted data.
		auto measure = m_edges.meter;
		const auto level = get_convert_to_s16() ?
			measure.submitted<s16>(data, requested, get_channels(), get_sampling_rate()) :
			measure.submitted<f32>(data, requested, get_channels(), get_sampling_rate());

		XAUDIO2_BUFFER buffer{};
		buffer.AudioBytes = BytesRequired;
		buffer.pAudioData = data;
		buffer.pContext = &m_slots.taken[index];
		m_timing.sending(index, uwp_device_timing::now());
		if (FAILED(m_source_voice->SubmitSourceBuffer(&buffer)))
		{
			m_timing.failed(index);
			uwp_audio::slot_pool::release(buffer.pContext);
			++uwp_audio::totals.rejected;
		}
		else
		{
			m_timing.sent(entry, uwp_device_timing::now(), requested, get_sampling_rate());
			m_edges.meter = measure;
			level.publish(uwp_continuity::totals);
			uwp_audio::totals.output(requested, supplied, get_sampling_rate());
		}
#else
		ensure(BytesRequired <= m_data_buf.size(), "XAudio internal buffer is too small. Report to developers!");

		const u32 sample_size = get_sample_size() * get_channels();
		u32 written = std::min(m_write_callback(BytesRequired, m_data_buf.data()), BytesRequired);
		written -= written % sample_size;

		if (written >= sample_size)
		{
			memcpy(m_last_sample.data(), m_data_buf.data() + written - sample_size, sample_size);
		}

		for (u32 i = written; i < BytesRequired; i += sample_size)
		{
			memcpy(m_data_buf.data() + i, m_last_sample.data(), sample_size);
		}

		XAUDIO2_BUFFER buffer{};
		buffer.AudioBytes = BytesRequired;
		buffer.pAudioData = static_cast<const BYTE*>(m_data_buf.data());
		// Avoid logging in callback and assume that this always succeeds, all errors are caught by error callback anyway
		m_source_voice->SubmitSourceBuffer(&buffer);
#endif
	}
}

void XAudio2Backend::OnCriticalError(HRESULT Error) noexcept
{
	XAudio.error("OnCriticalError() called: %s (0x%08x)", std::system_category().message(Error), static_cast<u32>(Error));

	std::lock_guard lock(m_state_cb_mutex);

	if (!m_reset_req.test_and_set() && m_state_callback)
	{
		m_state_callback(AudioStateEvent::UNSPECIFIED_ERROR);
	}
}

HRESULT XAudio2Backend::OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR new_default_device_id)
{
	XAudio.notice("OnDefaultDeviceChanged(flow=%s, role=%s, new_default_device_id=0x%x)", flow, role, new_default_device_id);

	if (!new_default_device_id)
	{
		XAudio.notice("OnDefaultDeviceChanged(): new_default_device_id empty");
		return S_OK;
	}

	// Listen only for one device role, otherwise we're going to receive more than one notification for flow type
	if (role != eConsole)
	{
		XAudio.notice("OnDefaultDeviceChanged(): we don't care about this device");
		return S_OK;
	}

	std::lock_guard lock(m_state_cb_mutex);

	// Non default device is used
	if (m_current_device.empty())
	{
		return S_OK;
	}

	const std::string new_device_id = wchar_to_utf8(std::wstring_view{new_default_device_id});

	if (flow == eRender || flow == eAll)
	{
		if (!m_reset_req.observe() && new_device_id != m_current_device)
		{
			m_default_dev_changed = true;

			if (m_state_callback)
			{
				m_state_callback(AudioStateEvent::DEFAULT_DEVICE_MAYBE_CHANGED);
			}
		}
	}

	return S_OK;
}
