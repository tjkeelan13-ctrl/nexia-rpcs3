#include "stdafx.h"
#include "Emu/emu_callbacks.h"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/Audio/audio_utils.h"
#include "Emu/Cell/PPUModule.h"
#include "Emu/Cell/timers.hpp"
#include "Emu/Cell/lv2/sys_process.h"
#include "Emu/Cell/lv2/sys_event.h"
#include "Emu/Cell/lv2/sys_mmapper.h"
#include "Emu/Cell/lv2/sys_memory.h"
#include "Emu/Memory/vm_var.h"
#include "Emu/savestate_utils.hpp"
#include "util/asm.hpp"
#include "util/vm.hpp"
#include "sysPrxForUser.h"
#include "cellAudio.h"
#ifdef RPCS3_UWP
#include "uwp/app/uwp_audio.h"
#include "Emu/Memory/vm_reservation.h"
#include "Emu/Cell/SPUThread.h"
#include "uwp/app/uwp_diagnostics.h"
#include "uwp/app/uwp_pacing.h"
#include "uwp/app/uwp_guest_trace.h"
#include "uwp/app/uwp_recovery.h"
#include "uwp/app/uwp_queue_trace.h"
#include "uwp/app/uwp_read_peak.h"
#include "uwp/app/uwp_writer_timing.h"
#include "uwp/app/uwp_source_timing.h"
#include "uwp/app/uwp_polling_audio.h"
#include "uwp/app/uwp_spu_defaults.h"
#endif
#include "util/video_provider.h"

#include <cmath>
#include <utility>
#if defined(RPCS3_UWP) && defined(_WIN32)
#include <windows.h>
#endif

LOG_CHANNEL(cellAudio);

extern atomic_t<recording_mode> g_recording_mode;

extern void lv2_sleep(u64 timeout, ppu_thread* ppu = nullptr);

template <>
void fmt_class_string<CellAudioError>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](CellAudioError value)
	{
		switch (value)
		{
		STR_CASE(CELL_AUDIO_ERROR_ALREADY_INIT);
		STR_CASE(CELL_AUDIO_ERROR_AUDIOSYSTEM);
		STR_CASE(CELL_AUDIO_ERROR_NOT_INIT);
		STR_CASE(CELL_AUDIO_ERROR_PARAM);
		STR_CASE(CELL_AUDIO_ERROR_PORT_FULL);
		STR_CASE(CELL_AUDIO_ERROR_PORT_ALREADY_RUN);
		STR_CASE(CELL_AUDIO_ERROR_PORT_NOT_OPEN);
		STR_CASE(CELL_AUDIO_ERROR_PORT_NOT_RUN);
		STR_CASE(CELL_AUDIO_ERROR_TRANS_EVENT);
		STR_CASE(CELL_AUDIO_ERROR_PORT_OPEN);
		STR_CASE(CELL_AUDIO_ERROR_SHAREDMEMORY);
		STR_CASE(CELL_AUDIO_ERROR_MUTEX);
		STR_CASE(CELL_AUDIO_ERROR_EVENT_QUEUE);
		STR_CASE(CELL_AUDIO_ERROR_AUDIOSYSTEM_NOT_FOUND);
		STR_CASE(CELL_AUDIO_ERROR_TAG_NOT_FOUND);
		}

		return unknown;
	});
}


cell_audio_config::cell_audio_config()
{
	raw = audio::get_raw_config();
}

void cell_audio_config::reset(bool backend_changed)
{
	if (!backend || backend_changed)
	{
		backend.reset();
		backend = g_emu_callbacks.get_audio();
	}

	cellAudio.notice("cellAudio initializing. Backend: %s", backend->GetName());

	const AudioFreq freq = AudioFreq::FREQ_48K;
	const AudioSampleSize sample_size = raw.convert_to_s16 ? AudioSampleSize::S16 : AudioSampleSize::FLOAT;

	const auto& [req_ch_cnt, downmix] = AudioBackend::get_channel_count_and_downmixer(0); // CELL_AUDIO_OUT_PRIMARY
	f64 cb_frame_len = 0.0;
	u32 ch_cnt = 2;
	audio_channel_layout ch_layout = audio_channel_layout::stereo;

	if (backend->Open(raw.audio_device, freq, sample_size, req_ch_cnt, raw.channel_layout))
	{
		cb_frame_len = backend->GetCallbackFrameLen();
		ch_cnt = backend->get_channels();
		ch_layout = backend->get_channel_layout();
		cellAudio.notice("Opened audio backend (sampling_rate=%d, sample_size=%d, channels=%d, layout=%s)", backend->get_sampling_rate(), backend->get_sample_size(), backend->get_channels(), backend->get_channel_layout());
	}
	else
	{
		cellAudio.error("Failed to open audio backend. Make sure that no other application is running that might block audio access (e.g. Netflix).");
	}

	audio_downmix = downmix;
	backend_ch_cnt = ch_cnt;
	backend_channel_layout = ch_layout;
	audio_channels = static_cast<u32>(req_ch_cnt);
	audio_sampling_rate = static_cast<u32>(freq);
	audio_block_period = AUDIO_BUFFER_SAMPLES * 1'000'000 / audio_sampling_rate;
	audio_sample_size = static_cast<u32>(sample_size);
	audio_min_buffer_duration = cb_frame_len + u32{AUDIO_BUFFER_SAMPLES} * 2.0 / audio_sampling_rate; // Add 2 blocks to allow jitter compensation

	audio_buffer_length = AUDIO_BUFFER_SAMPLES * audio_channels;

	desired_buffer_duration = std::max(static_cast<s64>(audio_min_buffer_duration * 1000), raw.desired_buffer_duration) * 1000llu;
	buffering_enabled = raw.buffering_enabled && raw.renderer != audio_renderer::null;

	minimum_block_period = audio_block_period / 2;
	maximum_block_period = (6 * audio_block_period) / 5;

	desired_full_buffers = buffering_enabled ? static_cast<u32>(desired_buffer_duration / audio_block_period) + 3 : 2;
	num_allocated_buffers = desired_full_buffers + EXTRA_AUDIO_BUFFERS;

	fully_untouched_timeout = static_cast<u64>(audio_block_period) * 2;
	partially_untouched_timeout = static_cast<u64>(audio_block_period) * 4;

	const bool raw_time_stretching_enabled = buffering_enabled && raw.enable_time_stretching && (raw.time_stretching_threshold > 0);

	time_stretching_enabled = raw_time_stretching_enabled;
	time_stretching_threshold = raw.time_stretching_threshold / 100.0f;
#ifdef RPCS3_UWP
	uwp_recovery_enabled = uwp_recovery::enabled(uwp_recovery::selected.load(), Emu.GetTitleID(), Emu.GetTitle(),
		buffering_enabled, raw.enable_time_stretching, desired_buffer_duration);
	// The guarded mixer recovery path applies to every eligible game.
	uwp_lbp_media = uwp_recovery_enabled;
	// Send PCM straight to the device ring. Even SoundTouch at 1.0
	// batches samples and withholds the tail until a future input block.
	if (uwp_recovery::fixed_rate(uwp_recovery_enabled, Emu.GetTitleID(), Emu.GetTitle()))
		time_stretching_enabled = false;
	uwp_audio::totals.recovery = uwp_recovery_enabled;
	uwp_audio::totals.target_ms = buffering_enabled ? static_cast<u32>(desired_buffer_duration / 1000) : 0;
	uwp_audio::totals.stretching = time_stretching_enabled;
#endif

	// Warn if audio backend does not support all requested features
	if (raw.buffering_enabled && !buffering_enabled)
	{
		cellAudio.error("Audio backend %s does not support buffering, this option will be ignored.", backend->GetName());

		if (raw.enable_time_stretching)
		{
			cellAudio.error("Audio backend %s does not support time stretching, this option will be ignored.", backend->GetName());
		}
	}
}

audio_ringbuffer::audio_ringbuffer(cell_audio_config& _cfg)
	: backend(_cfg.backend)
	, cfg(_cfg)
	, buf_sz(AUDIO_BUFFER_SAMPLES * _cfg.audio_channels)
{
	// Initialize buffers
	if (cfg.num_allocated_buffers > MAX_AUDIO_BUFFERS)
	{
		fmt::throw_exception("MAX_AUDIO_BUFFERS is too small");
	}

	for (u32 i = 0; i < cfg.num_allocated_buffers; i++)
	{
		buffer[i].reset(new float[buf_sz]{});
	}

	// Init audio dumper if enabled
	if (cfg.raw.dump_to_file)
	{
		m_dump.Open(static_cast<AudioChannelCnt>(cfg.audio_channels), static_cast<AudioFreq>(cfg.audio_sampling_rate), AudioSampleSize::FLOAT);
	}

	// Configure resampler
#ifdef RPCS3_UWP
	const bool low_latency = cfg.uwp_recovery_enabled;
#else
	constexpr bool low_latency = false;
#endif
	resampler.set_params(static_cast<AudioChannelCnt>(cfg.audio_channels), static_cast<AudioFreq>(cfg.audio_sampling_rate), low_latency);
	resampler.set_tempo(RESAMPLER_MAX_FREQ_VAL);

	const f64 buffer_dur_mult = [&]()
	{
		if (cfg.buffering_enabled)
		{
#ifdef RPCS3_UWP
			if (low_latency) return uwp_recovery::emergency_capacity(cfg.desired_buffer_duration) / 1'000'000.0 + 0.02;
#endif
			return cfg.desired_buffer_duration / 1'000'000.0 + 0.02; // Add 20ms to buffer to keep buffering algorithm happy
		}

		return cfg.audio_min_buffer_duration;
	}();

	cb_ringbuf.set_buf_size(static_cast<u32>(cfg.backend_ch_cnt * cfg.audio_sampling_rate * cfg.audio_sample_size * buffer_dur_mult));
	backend->SetWriteCallback(std::bind(&audio_ringbuffer::backend_write_callback, this, std::placeholders::_1, std::placeholders::_2));
	backend->SetStateCallback(std::bind(&audio_ringbuffer::backend_state_callback, this, std::placeholders::_1));
}

audio_ringbuffer::~audio_ringbuffer()
{
	if (get_backend_playing())
	{
		flush();
	}

	backend->Close();
}

f32 audio_ringbuffer::set_frequency_ratio(f32 new_ratio)
{
	frequency_ratio = static_cast<f32>(resampler.set_tempo(new_ratio));

	return frequency_ratio;
}

float* audio_ringbuffer::get_buffer(u32 num) const
{
	AUDIT(num < cfg.num_allocated_buffers);
	AUDIT(buffer[num]);
	return buffer[num].get();
}

u32 audio_ringbuffer::backend_write_callback(u32 size, void *buf)
{
	if (!backend_active.observe()) backend_active = true;

	return static_cast<u32>(cb_ringbuf.pop(buf, size, true));
}

void audio_ringbuffer::backend_state_callback(AudioStateEvent event)
{
	if (event == AudioStateEvent::DEFAULT_DEVICE_MAYBE_CHANGED)
	{
		backend_device_changed = true;
	}
}

u64 audio_ringbuffer::get_timestamp()
{
	return get_system_time();
}

float* audio_ringbuffer::get_current_buffer() const
{
	return get_buffer(cur_pos);
}

u64 audio_ringbuffer::get_enqueued_samples() const
{
	AUDIT(cfg.buffering_enabled);
	const u64 ringbuf_samples = cb_ringbuf.get_used_size() / (cfg.audio_sample_size * cfg.backend_ch_cnt);

	if (cfg.time_stretching_enabled)
	{
		return ringbuf_samples + resampler.samples_available();
	}

	return ringbuf_samples;
}

u64 audio_ringbuffer::get_enqueued_playtime() const
{
	AUDIT(cfg.buffering_enabled);

	return get_enqueued_samples() * 1'000'000 / cfg.audio_sampling_rate;
}

void audio_ringbuffer::enqueue(bool enqueue_silence, bool force)
{
	AUDIT(cur_pos < cfg.num_allocated_buffers);

	// Prepare buffer
	static float silence_buffer[u32{AUDIO_MAX_CHANNELS_COUNT} * u32{AUDIO_BUFFER_SAMPLES}]{};
	float* buf = silence_buffer;

	if (!enqueue_silence)
	{
		buf = buffer[cur_pos].get();
		cur_pos = (cur_pos + 1) % cfg.num_allocated_buffers;
	}

	if (!backend_active.observe() && !force
#ifdef RPCS3_UWP
		&& !cfg.uwp_recovery_enabled
#endif
	)
	{
		// backend is not ready yet
		return;
	}

	// Enqueue audio
	if (cfg.time_stretching_enabled)
	{
		resampler.put_samples(buf, AUDIO_BUFFER_SAMPLES);
	}
	else
	{
		// Since time stretching step is skipped, we can commit to buffer directly
		commit_data(buf, AUDIO_BUFFER_SAMPLES);
	}
}

void audio_ringbuffer::enqueue_silence(u32 buf_count, bool force)
{
	for (u32 i = 0; i < buf_count; i++)
	{
		enqueue(true, force);
	}
}

void audio_ringbuffer::process_resampled_data()
{
	if (!cfg.time_stretching_enabled) return;

	const auto& [buffer, samples] = resampler.get_samples(static_cast<u32>(cb_ringbuf.get_free_size() / (cfg.audio_sample_size * cfg.backend_ch_cnt)));
	if (samples) commit_data(buffer, samples);
}

void audio_ringbuffer::commit_data(f32* buf, u32 sample_cnt)
{
	const u32 sample_cnt_in = sample_cnt * cfg.audio_channels;
	const u32 sample_cnt_out = sample_cnt * cfg.backend_ch_cnt;

	// Dump audio if enabled
	m_dump.WriteData(buf, sample_cnt_in * static_cast<u32>(AudioSampleSize::FLOAT));

	// Record audio if enabled
	if (g_recording_mode != recording_mode::stopped)
	{
		utils::video_provider& provider = g_fxo->get<utils::video_provider>();
		provider.present_samples(reinterpret_cast<const u8*>(buf), sample_cnt, cfg.audio_channels);
	}

	// Downmix if necessary
	AudioBackend::downmix(sample_cnt_in, cfg.audio_channels, cfg.backend_channel_layout, buf, buf);
#ifdef RPCS3_UWP
	if (cfg.backend_ch_cnt == 5)
		uwp_audio::order_quad_lfe(buf, sample_cnt);
#endif

	if (cfg.backend->get_convert_to_s16())
	{
		AudioBackend::convert_to_s16(sample_cnt_out, buf, buf);
	}

#ifdef RPCS3_UWP
	if (cfg.uwp_recovery_enabled)
	{
		// The 20 ms headroom normally keeps the producer away from a
		// full ring. Count real commits only, never priming silence.
		const auto bytes = sample_cnt_out * cfg.audio_sample_size;
		const auto accepted = cb_ringbuf.push(buf, bytes);
		if (accepted != bytes)
			uwp_audio::totals.ring_rejected.fetch_add(1, std::memory_order_relaxed);
		else if (playing)
			uwp_audio::totals.direct_blocks.fetch_add(1, std::memory_order_relaxed);
		return;
	}
#endif
	cb_ringbuf.push(buf, sample_cnt_out * cfg.audio_sample_size);
}

void audio_ringbuffer::play()
{
	if (playing)
	{
		return;
	}

	playing = true;
	play_timestamp = get_timestamp();
	backend->Play();
}

#ifdef RPCS3_UWP
void audio_ringbuffer::suspend_playback()
{
	if (!playing) return;
	backend->SuspendPlayback();
	backend_active = false;
	playing = false;
}
#endif

void audio_ringbuffer::flush()
{
	backend->Pause();
	cb_ringbuf.writer_flush();
	resampler.flush();
	backend_active = false;
	playing = false;

	if (frequency_ratio != RESAMPLER_MAX_FREQ_VAL)
	{
		frequency_ratio = set_frequency_ratio(RESAMPLER_MAX_FREQ_VAL);
	}
}

u64 audio_ringbuffer::update(bool emu_is_paused)
{
	// Check emulator pause state
	if (emu_is_paused)
	{
		// Emulator paused
		if (playing)
		{
			flush();
		}
	}
	else
	{
		// Emulator unpaused
		play();
	}

	// Prepare timestamp
	const u64 timestamp = get_timestamp();

	// Store and return timestamp
	update_timestamp = timestamp;
	return timestamp;
}

void audio_port::tag(be_t<f32>* port_buf)
{
	// This tag will be used to make sure that the game has finished writing the audio for the next audio period
	// We use -0.0f in case games check if the buffer is empty. -0.0f == 0.0f evaluates to true, but std::signbit can be used to distinguish them
	const f32 tag = -0.0f;

	const u32 tag_first_pos = num_channels == 2 ? PORT_BUFFER_TAG_FIRST_2CH : PORT_BUFFER_TAG_FIRST_8CH;
	const u32 tag_delta = num_channels == 2 ? PORT_BUFFER_TAG_DELTA_2CH : PORT_BUFFER_TAG_DELTA_8CH;

	for (u32 tag_pos = tag_first_pos, tag_nr = 0; tag_nr < PORT_BUFFER_TAG_COUNT; tag_pos += tag_delta, tag_nr++)
	{
		port_buf[tag_pos] = tag;
		last_tag_value[tag_nr] = -0.0f;
	}

	// Mark the front right channel as well, see PORT_BUFFER_MARK_CHANNEL
	if (num_channels != 2)
	{
		for (u32 tag_nr = 0; tag_nr < PORT_BUFFER_TAG_COUNT; tag_nr++)
		{
			port_buf[mark_position(tag_nr)] = tag;
		}
	}

	prev_touched_tag_nr = -1;
}

namespace
{
#ifdef RPCS3_UWP
	// advance() and the next tag check run on the same mixer thread.
	// A decimated tick without an event is not a successful send.
	thread_local bool uwp_mix_delivered = false;
#endif

	void save_audio_memory(utils::serial& ar, const shared_ptr<lv2_memory>& memory)
	{
		ar(static_cast<bool>(memory));

		if (!memory)
		{
			return;
		}

		const bool registered = memory->exists || memory->key == SYS_MMAPPER_MIO_SHM_KEY;
		ar(registered);

		if (registered)
		{
			ar(memory->key);
		}
		else
		{
			memory->save_data(ar);
		}
	}

	shared_ptr<lv2_memory> load_audio_memory(utils::serial& ar)
	{
		if (!ar.pop<bool>())
		{
			return {};
		}

		if (ar.pop<bool>())
		{
			return ensure(g_fxo->get<ipc_manager<lv2_memory, u64>>().get(ar.pop<u64>()));
		}

		auto memory = make_shared<lv2_memory>(stx::exact_t<utils::serial&>(ar));
		ensure(memory->external_refs);
		ensure((g_fxo->get<ipc_manager<lv2_memory, u64>>().add(memory->key, [&] { return memory; }).first));
		return memory;
	}

	// Locks the audio mutex from a guest thread. Its holder can wait for a cpu_thread::suspend_all inside the
	// mmapper syscalls, so a waiter must acknowledge the suspend with cpu_flag::wait instead of blocking silently.
	// Only for functions accessing VM memory under the lock, the others simply set cpu_flag::wait on entry.
	// check_state() may block, so it is performed while the mutex is not owned.
	std::unique_lock<shared_mutex> lock_audio(shared_mutex& mutex)
	{
		std::unique_lock lock(mutex, std::try_to_lock);

		if (lock)
		{
			return lock;
		}

		cpu_thread* cpu = cpu_thread::get_current();

		if (!cpu || cpu->state & cpu_flag::wait)
		{
			lock.lock();
			return lock;
		}

		do
		{
			cpu->state += cpu_flag::wait;
			mutex.lock_unlock();
			cpu->check_state();
		}
		while (!lock.try_lock());

		return lock;
	}

	shared_ptr<lv2_memory> acquire_audio_memory(u32 id)
	{
		return idm::get<lv2_obj, lv2_memory>(id, [](lv2_memory& memory)
		{
			memory.external_refs++;
		});
	}

	void release_audio_memory(shared_ptr<lv2_memory>& memory)
	{
		if (memory)
		{
			std::lock_guard lock(id_manager::g_mutex);
			ensure(memory->external_refs--);
			memory->release_memory();
			memory.reset();
		}
	}
}

cell_audio_thread::cell_audio_thread(utils::serial& ar)
	: cell_audio_thread()
{
	ar(init, shared_area, shared_address, shared_refs, ports);

	if (!init)
	{
		return;
	}

	ar(key_count, event_period);

	keys.resize(ar.pop<u64>());

	for (key_info& k : keys)
	{
		ar(k.start_period, k.flags, k.source);
		k.port = lv2_event_queue::load_ptr(ar, k.port, "audio");
	}

	ar(free_port_count, free_ports, free_indices);
	shared_memory = load_audio_memory(ar);
	for (auto& memory : port_memories)
	{
		memory = load_audio_memory(ar);
	}
}

void cell_audio_thread::save(utils::serial& ar)
{
	USING_SERIALIZATION_VERSION(cellAudio);

	// closed ports keep their descriptor after audio quits
	ar(init, shared_area, shared_address, shared_refs, ports);

	if (!init)
	{
		return;
	}

	ar(key_count, event_period);
	ar(static_cast<u64>(keys.size()));

	for (const key_info& k : keys)
	{
		ar(k.start_period, k.flags, k.source);
		lv2_event_queue::save_ptr(ar, k.port.get());
	}

	ar(free_port_count, free_ports, free_indices);
	save_audio_memory(ar, shared_memory);
	for (const auto& memory : port_memories)
	{
		save_audio_memory(ar, memory);
	}
}

be_t<f32>* cell_audio_thread::get_buffer(const audio_port& port, s32 offset) const
{
	// caller holds the audio mutex, port_memories keeps the buffer alive after the game unmaps it
	return reinterpret_cast<be_t<f32>*>((*port_memories[port.number]->shm.observe())->get()) + port.position(offset) * port.block_size();
}

std::tuple<u32, u32, u32, u32> cell_audio_thread::count_port_buffer_tags()
{
	std::lock_guard lock(mutex);

	AUDIT(cfg.buffering_enabled);

	u32 active = 0;
	u32 in_progress = 0;
	u32 untouched = 0;
	u32 incomplete = 0;
#ifdef RPCS3_UWP
	static_assert(AUDIO_PORT_COUNT == uwp_continuity::port_count);
	m_uwp_starts_seen = std::exchange(m_uwp_pending_starts, 0u);
	m_uwp_open_mask = 0;
	m_uwp_polling = cfg.uwp_lbp_media && std::none_of(keys.begin(), keys.end(), [](const key_info& key)
	{
		return key.port && !(key.flags & CELL_AUDIO_EVENTFLAG_NOMIX);
	});
	m_uwp_started_mask = m_uwp_missing_mask = m_uwp_front_mask = 0;
	m_uwp_ahead = 0;
	m_uwp_lbp1_group = 0;
	m_uwp_near_wrap = false;
	m_uwp_lookahead.last_pair = false;
	m_uwp_lookahead.successors = 0;
	audio_port* pending_pair = nullptr;
#endif

	for (u32 port_index = 0; port_index < ports.size(); port_index++)
	{
		audio_port& port = ports[port_index];

		if (port.state != audio_port_state::started) continue;
		active++;
#ifdef RPCS3_UWP
		m_uwp_open_mask |= 1u << port_index;
#endif
		if (!port.num_channels) continue;
#ifdef RPCS3_UWP
		m_uwp_started_mask |= 1u << port_index;
		if (cfg.uwp_recovery_enabled && m_uwp_polling && port.num_blocks == 8 && (port.num_channels == 2 || port.num_channels == 8))
			m_uwp_lbp1_group |= 1u << port_index;
		if (cfg.uwp_recovery_enabled && port.num_blocks > 1 && (port.num_channels == 2 || port.num_channels == 8))
		{
			// Read-only lookahead under the same mutex as the tag reader.
			// A writer filling the most recently cleared slot is about to
			// wrap around. Let it progress instead of holding any port.
			// prepare_lbp_port tags the entire ring before the first write.
			// A decoder can therefore have supplied a silent successor or
			// filled the ring before its very first index change.
			if (uwp_audio::slot_written(get_buffer(port, 1), port.block_size(), port.num_channels,
				cfg.uwp_lbp_media || port.active_counter >= port.num_blocks))
			{
				m_uwp_ahead |= 1u << port_index;
				// Wait until all active ports are known before reading
				// a third block. A second writer disqualifies this hint.
				if (m_uwp_lookahead.enabled && m_uwp_polling && active == 1 && port.num_blocks >= 4)
					pending_pair = &port;
			}
			if ((cfg.uwp_lbp_media || port.active_counter) && uwp_audio::slot_written(get_buffer(port, port.num_blocks - 1),
				port.block_size(), port.num_channels, true)) m_uwp_near_wrap = true;
		}
#endif

		auto port_buf = get_buffer(port);

		// Find the last tag that has been touched
		const u32 tag_first_pos = port.num_channels == 2 ? PORT_BUFFER_TAG_FIRST_2CH : PORT_BUFFER_TAG_FIRST_8CH;
		const u32 tag_delta = port.num_channels == 2 ? PORT_BUFFER_TAG_DELTA_2CH : PORT_BUFFER_TAG_DELTA_8CH;

		u32 last_touched_tag_nr = port.prev_touched_tag_nr;
		bool retouched = false;
		bool tag_moved = false;
		for (u32 tag_pos = tag_first_pos, tag_nr = 0; tag_nr < PORT_BUFFER_TAG_COUNT; tag_pos += tag_delta, tag_nr++)
		{
			const f32 val = port_buf[tag_pos];
			f32& last_val = port.last_tag_value[tag_nr];

			if (val != last_val || (last_val == -0.0f && std::signbit(last_val) && !std::signbit(val)))
			{
				last_val = val;

				retouched |= (tag_nr <= port.prev_touched_tag_nr) && port.prev_touched_tag_nr != umax;
				last_touched_tag_nr = tag_nr;
				tag_moved = true;
			}
		}

		if (tag_moved)
		{
			// This port reaches its surround channels, so its tags track it on their own and the marks below
			// are never consulted for it.
			m_periods_without_tag[port_index] = 0;
			m_front_only_port[port_index] = false;
		}

		// Decide whether the buffer is untouched, in progress, incomplete, or complete
		if (last_touched_tag_nr == umax)
		{
			// No tag has been touched yet. That normally means the buffer is untouched, but it also happens
			// when the game filled the front channels only: no tag can ever move then, and the port would
			// stay silent forever. The marks tell the two apart. They are only consulted once this port has
			// gone long enough without moving a tag to rule out a game writing the buffer one channel at a
			// time, which looks identical in between its front right and its center pass.
			bool& front_only = m_front_only_port[port_index];

			if (!front_only && port.num_channels != 2 && m_periods_without_tag[port_index] > PORT_FRONT_ONLY_SETTLE_PERIODS)
			{
				for (u32 tag_nr = 0; tag_nr < PORT_BUFFER_TAG_COUNT; tag_nr++)
				{
					const f32 val = port_buf[port.mark_position(tag_nr)];

					if (val != -0.0f || !std::signbit(val))
					{
						front_only = true;
						break;
					}
				}

				if (front_only && !m_front_only_reported[port_index])
				{
					m_front_only_reported[port_index] = true;
					cellAudio.notice("Port %u carries front channel audio only (num_channels=%u). Its buffer tags all sit on surround channels and can never move, so the front channel marks decide whether it is silent.", port.number, port.num_channels);
				}
			}

			bool supplied = front_only;
#ifdef RPCS3_UWP
			if (cfg.uwp_recovery_enabled && port.num_channels == 8)
			{
				supplied = uwp_audio::front_written(PORT_BUFFER_TAG_COUNT, front_only, [&](u32 i)
				{
					const f32 value = port_buf[port.mark_position(i)];
					return value != 0.f || !std::signbit(value);
				});
				if (supplied) m_uwp_front_mask |= 1u << port_index;
			}
#endif
			if (!supplied)
			{
				// nothing has been written at all, or this port has not settled yet
				untouched++;
#ifdef RPCS3_UWP
				m_uwp_missing_mask |= 1u << port_index;
#endif
			}
			else
			{
				// The game only ever fills the front channels of this port, so the block is as complete as it
				// is ever going to get. Incomplete is the verdict that says so, and it still gets mixed.
				incomplete++;
			}
		}
		else if (last_touched_tag_nr == PORT_BUFFER_TAG_COUNT - 1)
		{
			if (retouched)
			{
				// we retouched, so wait at least once more to make sure no more tags get touched
				in_progress++;
			}

			// buffer has been completely filled
			port.prev_touched_tag_nr = last_touched_tag_nr;
		}
		else if (last_touched_tag_nr == port.prev_touched_tag_nr)
		{
			if (retouched)
			{
				// we retouched, so wait at least once more to make sure no more tags get touched
				in_progress++;
			}
			else
			{
				// hasn't been touched since the last call
				incomplete++;
			}
		}
		else
		{
			// the touched tag changed since the last call
			in_progress++;
			port.prev_touched_tag_nr = last_touched_tag_nr;
		}
	}

#ifdef RPCS3_UWP
	if (active < 2 || m_uwp_lbp1_group != m_uwp_open_mask ||
		uwp_diagnostics::game_code.load(std::memory_order_relaxed) != 1)
		m_uwp_lbp1_group = 0;
	if (pending_pair && active == 1 && !in_progress && !untouched && !incomplete)
	{
		m_uwp_lookahead.scan(pending_pair->num_blocks, m_uwp_near_wrap, [&](unsigned offset)
		{
			return uwp_audio::slot_written(get_buffer(*pending_pair, static_cast<s32>(offset)),
				pending_pair->block_size(), pending_pair->num_channels, true);
		});
	}
#endif
	return std::make_tuple(active, in_progress, untouched, incomplete);
}

// Called under mutex. A start between the tag scan and the commit
// belongs to the NEXT period. This includes reopening the same slot.
bool cell_audio_thread::current_port(const audio_port& port) const
{
#ifdef RPCS3_UWP
	if (cfg.uwp_lbp_media && (m_uwp_pending_starts & (1u << port.number))) return false;
#endif
	return port.state == audio_port_state::started;
}

#ifdef RPCS3_UWP
// A movie decoder can prime its ring before calling cellAudioPortStart.
// Mark empty blocks at allocation or after a successful stop, before
// that producer can prepare the following segment. Never tag over PCM.
void cell_audio_thread::prepare_lbp_port(audio_port& port, bool clear)
{
	// A stopped port can still be queried until its next start. A fresh
	// allocation must never see timestamps from the previous owner.
	if (!clear) m_uwp_tags[port.number].clear();
	m_periods_without_tag[port.number] = 0;
	m_front_only_port[port.number] = false;
	for (u32 i = 0; i < port.num_blocks; i++)
	{
		auto* block = get_buffer(port, i);
		if (clear) std::memset(block, 0, port.block_size() * sizeof(float));
		if (port.num_channels) port.tag(block);
	}

	// Use the retained server mapping, just as the mixer does. A guest
	// may remove its mapping independently before it stops the port.
	auto* indices = reinterpret_cast<be_t<u64>*>((*shared_memory->shm.observe())->get());
	indices[port.server_index * 2] = port.cur_pos;
}
#endif

void cell_audio_thread::reset_ports(s32 offset)
{
	// Memset buffer to 0 and tag
	for (u32 port_index = 0; port_index < ports.size(); port_index++)
	{
		audio_port& port = ports[port_index];

		if (!current_port(port)) continue;

		auto* buffer = get_buffer(port, offset);
		memset(buffer, 0, port.block_size() * sizeof(float));

		if (cfg.buffering_enabled && port.num_channels)
		{
			port.tag(buffer);

			// One period is about to elapse for this port. count_port_buffer_tags() zeroes this again as
			// soon as it sees a tag move, so it counts periods during which none did.
			if (m_periods_without_tag[port_index] < 0xFF)
			{
				m_periods_without_tag[port_index]++;
			}
		}
	}
}

// Caller owns mutex. Publish the new read index in the same critical
// section as the final read, before any device or diagnostic work.
bool cell_audio_thread::consume_ports(u64 timestamp)
{
	// update ports
	reset_ports(0);

	be_t<u64>* indices = nullptr;
#ifdef RPCS3_UWP
	static_assert(uwp_audio::tag_history::capacity >= AUDIO_MAX_BLOCK_COUNT);
	// Convert once at consumption so a later pause or clock adjustment
	// cannot change the guest time reported for a completed block.
	const auto guest_time = cfg.uwp_lbp_media ? get_guest_system_time(timestamp) : 0;
	m_uwp_group_lead = 7;
#endif

	for (audio_port& port : ports)
	{
		if (!current_port(port)) continue;

		port.global_counter = m_counter;
		port.active_counter++;
		port.timestamp = timestamp;
#ifdef RPCS3_UWP
		if (cfg.uwp_lbp_media) m_uwp_tags[port.number].commit(m_counter, guest_time);
		// Just the tag marks ahead of the consumed slot. No lookahead
		// data can authorize a read or move an index.
		if (m_uwp_lbp1_group && !m_uwp_missing_mask && m_uwp_group_lead)
			m_uwp_group_lead = uwp_recovery::contiguous_lead(m_uwp_group_lead + 1, [&](unsigned offset)
			{
				return uwp_audio::slot_written(get_buffer(port, static_cast<s32>(offset)),
					port.block_size(), port.num_channels, true);
			});
#endif

		port.cur_pos = port.position(1);

		if (!indices)
		{
			indices = reinterpret_cast<be_t<u64>*>((*shared_memory->shm.observe())->get());
		}

		indices[port.server_index * 2] = port.cur_pos;
	}

	return indices != nullptr;
}

#ifdef RPCS3_UWP
bool cell_audio_thread::consume_empty_ports(u64 timestamp)
{
	std::lock_guard lock(mutex);
	// The last empty scan ran before the writer deadline check. A block
	// that arrived since then still belongs to this mix. Scan it again
	// through the ordinary tag path instead of clearing it as silence.
	for (const audio_port& port : ports)
	{
		if (current_port(port) && (port.num_channels == 2 || port.num_channels == 8) &&
			uwp_audio::unmarked_samples(get_buffer(port), port.block_size()))
		{
			return false;
		}
	}
	return consume_ports(timestamp);
}
#endif

void cell_audio_thread::advance(u64 timestamp, bool consumed)
{
#ifdef RPCS3_UWP
	const u64 advance_start = cfg.uwp_recovery_enabled ? get_system_time() : 0;
#endif
	ringbuffer->process_resampled_data();

	std::unique_lock lock(mutex);

	[[maybe_unused]] const bool moved = consumed || consume_ports(timestamp);

	if (cfg.buffering_enabled)
	{
		// Calculate rolling average of enqueued playtime
		m_average_playtime = cfg.period_average_alpha * ringbuffer->get_enqueued_playtime() + (1.0f - cfg.period_average_alpha) * m_average_playtime;
	}

#ifdef RPCS3_UWP
	if (m_uwp_queue_pressure) --m_uwp_queue_pressure;
	if (cfg.uwp_recovery_enabled && m_counter && timestamp >= m_last_period_end + 10'000)
	{
		const u64 duration = timestamp - m_last_period_end;
		uwp_audio::record_delay(uwp_audio::totals.period_peak, duration);
		++uwp_audio::totals.delayed_periods;
		if (duration >= 30'000) ++uwp_audio::totals.interrupted;
		if (duration > cfg.audio_block_period)
			uwp_audio::totals.delay_us.fetch_add(duration - cfg.audio_block_period, std::memory_order_relaxed);
	}
#endif
	m_counter++;
	m_last_period_end = timestamp;
	m_dynamic_period = 0;

	// send aftermix event (normal audio event)
	std::array<shared_ptr<lv2_event_queue>, MAX_AUDIO_EVENT_QUEUES> queues;
	u32 queue_count = 0;

	event_period++;

	for (const key_info& key_inf : keys)
	{
		if (key_inf.flags & CELL_AUDIO_EVENTFLAG_NOMIX)
		{
			continue;
		}

		if ((queues[queue_count] = key_inf.port))
		{
			u32 periods = 1;

			if (key_inf.flags & CELL_AUDIO_EVENTFLAG_DECIMATE_2)
			{
				periods *= 2;
			}

			if (key_inf.flags & CELL_AUDIO_EVENTFLAG_DECIMATE_4)
			{
				// If both flags are set periods is set to x8
				periods *= 4;
			}

			if ((event_period ^ key_inf.start_period) & (periods - 1))
			{
				// The time has not come for this key to receive event
				queues[queue_count].reset();
				continue;
			}

			event_sources[queue_count] = key_inf.source;
			event_data3[queue_count] = (key_inf.flags & CELL_AUDIO_EVENTFLAG_BEFOREMIX) ? key_inf.source : 0;
			queue_count++;
		}
	}

#ifdef RPCS3_UWP
	// Eight 16-byte read indices share a single 128-byte reservation.
	// Publish all of them first. Outside the mixer lock, prompt only a
	// registered waiter on this exact line, never synthesize a MIX event.
	const u32 index_line = cfg.uwp_lbp_media && moved ? shared_address : 0;
#endif
	lock.unlock();

#ifdef RPCS3_UWP
	if (index_line && uwp_pacing::active.load(std::memory_order_relaxed) &&
		uwp_pacing::has_spu_waiter(index_line, spu_thread::g_spu_waiters_by_value))
	{
		for (u64 stamp : {0ull, 128ull})
		{
			if (auto flag = vm::reservation_notifier_notify(index_line, stamp, true))
			{
				flag->notify_all();
				uwp_pacing::record(uwp_pacing::index_notifications);
			}
		}
	}
	uwp_mix_delivered = queue_count != 0;
	// Snapshot once per period. Multiple notification queues rejecting
	// this same advance do not establish a second pressure event.
	const bool recent_full_mix = m_uwp_queue_pressure != 0;
	const u64 send_start = advance_start ? get_system_time() : 0;
	if (advance_start) uwp_audio::record_delay(uwp_audio::totals.advance_peak, send_start - advance_start);
#endif
	for (u32 i = 0; i < queue_count; i++)
	{
		lv2_obj::notify_all_t notify;
#ifdef RPCS3_UWP
		const uwp_queue_trace::source_scope trace_mix{uwp_queue_trace::source::mix};
#endif
		[[maybe_unused]] const auto sent = queues[i]->send(event_sources[i], CELL_AUDIO_EVENT_MIX, 0, event_data3[i]);
#ifdef RPCS3_UWP
		if (sent != CELL_OK) uwp_mix_delivered = false;
		if (sent == CELL_EBUSY && cfg.uwp_recovery_enabled)
		{
			// A guest consumer is behind. Do not issue accelerated MIX
			// events on top of its full queue or duplicate the old event.
			uwp_pacing::note_full_mix(get_system_time(), recent_full_mix);
			m_uwp_queue_pressure = 8;
			++uwp_audio::totals.queue_full;
			if (uwp_diagnostics::game_code.load(std::memory_order_relaxed) == 2)
				uwp_read_peak::mix_io.rejected(uwp_pacing::foreground_reads.load(std::memory_order_relaxed) != 0,
					uwp_read_peak::flushes.active.load(std::memory_order_relaxed) != 0);
		}
#endif
	}
#ifdef RPCS3_UWP
	if (send_start && queue_count)
		uwp_audio::record_delay(uwp_audio::totals.send_peak, get_system_time() - send_start, &uwp_audio::totals.long_sends);
#endif
}

namespace audio
{
	cell_audio_config::raw_config get_raw_config()
	{
		return
		{
			.audio_device = g_cfg.audio.audio_device,
			.buffering_enabled = static_cast<bool>(g_cfg.audio.enable_buffering),
			.desired_buffer_duration = g_cfg.audio.desired_buffer_duration,
			.enable_time_stretching = static_cast<bool>(g_cfg.audio.enable_time_stretching),
			.time_stretching_threshold = g_cfg.audio.time_stretching_threshold,
			.convert_to_s16 = static_cast<bool>(g_cfg.audio.convert_to_s16),
			.dump_to_file = static_cast<bool>(g_cfg.audio.dump_to_file),
			.channel_layout = g_cfg.audio.channel_layout,
			.renderer = g_cfg.audio.renderer,
			.provider = g_cfg.audio.provider
		};
	}

	void configure_audio(bool force_reset)
	{
		if (g_cfg.audio.provider != audio_provider::cell_audio)
		{
			return;
		}

		if (auto& g_audio = g_fxo->get<cell_audio>(); g_fxo->is_init<cell_audio>())
		{
			// Only reboot the audio renderer if a relevant setting changed
			const cell_audio_config::raw_config new_raw = get_raw_config();

			if (const cell_audio_config::raw_config raw = g_audio.cfg.raw;
				force_reset ||
				raw.audio_device != new_raw.audio_device ||
				raw.desired_buffer_duration != new_raw.desired_buffer_duration ||
				raw.buffering_enabled != new_raw.buffering_enabled ||
				raw.time_stretching_threshold != new_raw.time_stretching_threshold ||
				raw.enable_time_stretching != new_raw.enable_time_stretching ||
				raw.convert_to_s16 != new_raw.convert_to_s16 ||
				raw.renderer != new_raw.renderer ||
				raw.dump_to_file != new_raw.dump_to_file)
			{
				std::lock_guard lock{g_audio.emu_cfg_upd_m};
				g_audio.cfg.new_raw = new_raw;
				g_audio.m_update_configuration = raw.renderer != new_raw.renderer ? audio_backend_update::ALL : audio_backend_update::PARAM;
			}
		}
	}
}

void cell_audio_thread::update_config(bool backend_changed)
{
	std::lock_guard lock(mutex);

	// Clear ringbuffer
	ringbuffer.reset();

	// Reload config
	cfg.reset(backend_changed);

	// Allocate ringbuffer
	ringbuffer.reset(new audio_ringbuffer(cfg));

	// Reset thread state
#ifdef RPCS3_UWP
	// A reconfiguration reuses block numbers. Invalidate the prior
	// timeline here, while holding mutex. New threads start empty.
	for (auto& history : m_uwp_tags) history.clear();
#endif
	reset_counters();
}

void cell_audio_thread::reset_counters()
{
	m_counter = 0;
	m_start_time = ringbuffer->get_timestamp();
	m_last_period_end = m_start_time;
	m_dynamic_period = 0;
	m_audio_should_restart = true;
}

cell_audio_thread::cell_audio_thread()
{
}

void cell_audio_thread::operator()()
{
	// Initialize loop variables (regardless of provider in order to initialize timestamps)
	reset_counters();

	if (cfg.raw.provider != audio_provider::cell_audio)
	{
		return;
	}

	// Init audio config
	cfg.reset();

	// Allocate ringbuffer
	ringbuffer.reset(new audio_ringbuffer(cfg));

	thread_ctrl::scoped_priority high_prio(+1);

	while (Emu.IsPausedOrReady())
	{
		thread_ctrl::wait_for(5000);
	}

#ifdef RPCS3_UWP
	uwp_recovery::reserve recovery;
	uwp_recovery::stream_grace grace;
	uwp_recovery::partial_gap blanks;
	uwp_recovery::block_clock mixer_clock;
	uwp_recovery::media_clock media;
	uwp_recovery::event_gap events;
	const bool lbp = uwp_lbp::supported(Emu.GetTitleID(), Emu.GetTitle());
	const bool infamous = uwp_spu::is_infamous(Emu.GetTitleID());
	m_uwp_lookahead.enabled = infamous;
	const bool lbp1_reserve = lbp && Emu.GetTitleID() == "BCUS98148";
	const bool lbp2_reserve = lbp && Emu.GetTitleID() == "BCUS98372";
	const bool story_mix = lbp2_reserve || (lbp && uwp_rsx::is_lbp3(Emu.GetTitleID()));
	uwp_protected_park::source_transitions sources;
	bool supply_limited = false;
	uwp_recovery::mix_reserve reserve;
	uwp_recovery::steady_refill steady;
	uwp_recovery::group_guard group;
	uwp_audio::phrase_probe phrases;
	uwp_recovery::mixer_wake wake;
	uwp_audio::mixer_edges edges;
	uwp_recovery::polling_gap polling;
	uwp_recovery::polling_handoff handoff;
	uwp_polling_audio::stream single;
	const auto polling_port = [&]() -> u32
	{
		return !media.active && m_uwp_polling && m_uwp_started_mask == m_uwp_open_mask &&
			!g_cfg.audio.disable_sampling_skip ? m_uwp_started_mask : 0;
	};
	const auto polling_group = [&](u64 now)
	{
		return media.active && now >= media.through && m_uwp_polling &&
			m_uwp_started_mask == m_uwp_open_mask && !g_cfg.audio.disable_sampling_skip;
	};
	const auto event_group = [&](u64 now)
	{
		return media.active && now >= media.through && !m_uwp_polling &&
			(m_uwp_started_mask & (m_uwp_started_mask - 1)) && m_uwp_started_mask == m_uwp_open_mask &&
			!g_cfg.audio.disable_sampling_skip;
	};
	uwp_continuity::mix_dependency_budget event_budget;
	uwp_continuity::writer_guard writers;
	static_assert(AUDIO_PORT_COUNT == uwp_writer_timing::tracker::ports);
	uwp_writer_timing::tracker writer_timing;
	uwp_audio::partial_write_guard partial_write;
	uwp_audio::output_admission output_gate;
	uwp_audio::mix_comparison repeats;
	bool limited = false, paced = false, burst_limited = false, lead_limited = false, batch_paced = false;
	u32 previous_missing = 0;
	u32 restarted = 0;
	const auto finish_media = [&](u32 sound, const float* audible_mix = nullptr, bool blank = false)
	{
		if (!cfg.uwp_lbp_media) return;
		const u32 missing = m_uwp_missing_mask & m_uwp_open_mask;
		if (restarted)
		{
			repeats.reset();
			phrases.reset();
			steady = {};
			group = {};
		}
		if (lbp && phrases.observe(missing ? nullptr : audible_mix, AUDIO_BUFFER_SAMPLES, cfg.audio_channels, m_uwp_started_mask))
			uwp_protected_park::audio_detail.phrase_matches.fetch_add(1, std::memory_order_relaxed);
		repeats.observe(audible_mix, cfg.audio_buffer_length, missing ? 0 : m_uwp_started_mask, uwp_audio::totals);
		if (m_uwp_polling) uwp_pacing::record(uwp_pacing::poll_blocks);
		if (writers.held && writers.short_probe) uwp_pacing::record(uwp_pacing::short_holds);
		const bool pending = missing && uwp_pacing::signal_pending();
		if (missing && !sound)
		{
			uwp_pacing::record(uwp_pacing::starved);
			if (pending) uwp_pacing::record(uwp_pacing::starved_wait);
		}
		if (!missing && !sound) uwp_pacing::record(uwp_pacing::quiet_writes);
		if (sound & previous_missing) uwp_pacing::record(uwp_pacing::late_releases);
		previous_missing = missing;
		if (!missing && uwp_pacing::demand_driven(uwp_pacing::session_assist.load(std::memory_order_relaxed)))
			uwp_pacing::update_audio(0, false);
		const auto starts = std::exchange(restarted, 0u);
		uwp_continuity::local_ports.push(m_uwp_started_mask, missing, sound, starts);
		// Use the actual commit time for host recovery bookkeeping.
		// The guest block timestamp remains unchanged.
		const auto held = writers.held ? writers.watched : 0u;
		const auto opened = writers.opened;
		const auto commit_time = get_system_time();
		const auto port = polling_port();
		const bool early = m_dynamic_period < cfg.audio_block_period &&
			commit_time < m_last_period_end + cfg.audio_block_period;
		single.commit(port, missing != 0, sound != 0, m_uwp_ahead != 0, held != 0,
			held && writers.adaptive_single, early, port && missing ? ringbuffer->get_enqueued_playtime() : 0,
			{commit_time, cfg.audio_block_period, held && writers.repaying, burst_limited, lead_limited, infamous, batch_paced, supply_limited});
		events.finish_probe(group);
		const bool capped = lbp && !starts && (event_group(commit_time) || polling_group(commit_time)) &&
			group.finish(m_uwp_started_mask, missing, sound, !m_uwp_polling, writers.held);
		bool repaid = false;
		if (starts || !m_uwp_lbp1_group || !polling_group(commit_time))
			handoff = {};
		else
			handoff.commit(commit_time, m_uwp_lbp1_group, missing, sound, writers.held,
				m_uwp_near_wrap, m_uwp_group_lead, uwp_recovery::lbp1_poll);
		if (starts || !polling_group(commit_time))
			polling = {};
		else
		{
			const auto refund = polling.commit(m_uwp_started_mask, missing, sound, m_uwp_ahead,
				m_uwp_queue_pressure != 0, ringbuffer->get_enqueued_playtime(), cfg.audio_block_period, m_uwp_near_wrap);
			// Only offset the media clock for a block actually borrowed
			// from this stream. Fractional time and sample rate stay intact.
			if (refund && media.due > refund) media.due -= refund;
			repaid = refund != 0;
		}
		if (starts || !event_group(commit_time))
		{
			media.refill = {};
			events = {};
		}
		else
		{
			const auto depth = ringbuffer->get_enqueued_playtime();
			events.commit(m_uwp_started_mask, missing, sound, m_uwp_ahead,
				pending || m_uwp_queue_pressure, m_uwp_near_wrap, depth,
				cfg.audio_block_period, wake.recent_hazard(commit_time), lbp ? cfg.desired_buffer_duration : 0,
				lbp && (capped || events.span || pending || m_uwp_queue_pressure),
				lbp2_reserve, media.refill.deferred != 0, m_uwp_queue_pressure == 8, story_mix,
				media.refill.fits(cfg.audio_block_period), blank);
			if (events.covered) media.refill.defer(cfg.audio_block_period);
		}
		const bool ordinary = media.refill.deferred != 0;
		if (ordinary)
		{
			// Never run through a pending writer, a full queue, movie
			// playback or a period already catching up from a late wake.
			const bool ready = sound && !missing && !m_uwp_queue_pressure && !m_uwp_near_wrap &&
				(m_uwp_ahead & m_uwp_started_mask) == m_uwp_started_mask &&
				commit_time <= media.due + cfg.audio_block_period / 12;
			const auto refund = media.refill.commit(ready, ringbuffer->get_enqueued_playtime(),
				cfg.desired_buffer_duration, cfg.audio_block_period);
			if (media.due > refund) media.due -= refund;
			repaid = refund != 0;
		}
		if (lbp && !starts && (event_group(commit_time) || polling_group(commit_time)))
		{
			const bool driven = !m_uwp_polling;
			auto& owed = driven ? media.refill.deferred : polling.credit;
			const bool ready = !repaid && sound && !missing && !held && !m_uwp_queue_pressure &&
				commit_time <= media.due + cfg.audio_block_period / 12;
			const bool wrapped = ready && driven && steady.supplied_wrap(story_mix, m_uwp_near_wrap,
				m_uwp_started_mask, m_uwp_ahead, wake.recent_hazard(commit_time));
			const auto refund = steady.commit(m_uwp_started_mask, driven, ready && (!m_uwp_near_wrap || wrapped),
				owed ? ringbuffer->get_enqueued_playtime() : 0,
				driven ? cfg.desired_buffer_duration : (std::min<u64>)(cfg.desired_buffer_duration, polling.horizon),
				cfg.audio_block_period, owed, wrapped, story_mix);
			if (media.due > refund) media.due -= refund;
			if (lbp2_reserve && driven)
			{
				const bool outage = events.covered || (m_uwp_queue_pressure && missing == m_uwp_started_mask);
				const auto step = reserve.commit(m_uwp_started_mask, ready && (!m_uwp_near_wrap || wrapped) && !wake.recent_hazard(commit_time),
					outage, ordinary, ringbuffer->get_enqueued_playtime(), cfg.desired_buffer_duration, cfg.audio_block_period);
				if (step && media.due > step)
				{
					media.due -= step;
					if (wrapped) steady.wrapped_step = step;
					uwp_protected_park::audio_detail.reserve_us.fetch_add(static_cast<u32>(step), std::memory_order_relaxed);
				}
			}
			else reserve = {};
		}
		else
		{
			reserve = {};
			steady = {};
			group = {};
		}
		if (infamous)
			uwp_protected_park::overlay33.commit(commit_time, sources.prior, m_uwp_started_mask, starts, missing, sound);
		if (lbp || infamous)
			sources.commit(m_uwp_started_mask, starts, missing, sound, supply_limited,
				m_uwp_queue_pressure != 0, m_uwp_near_wrap, m_uwp_ahead != 0,
				missing ? ringbuffer->get_enqueued_playtime() : 0, uwp_protected_park::audio_detail);
		if (!starts && held && event_budget.until && writers.until == event_budget.until)
			uwp_protected_park::audio_detail.limited((sound & held) != 0);
		event_budget = {};
		writers.finish(commit_time, m_uwp_open_mask, missing, sound, uwp_continuity::totals, m_uwp_ahead);
		writer_timing.commit(commit_time, m_uwp_started_mask, starts, missing, sound,
			held, opened, m_uwp_near_wrap, m_uwp_queue_pressure != 0, pending);
	};
	atomic_t<u32, 128> idle_line{0};
	const bool timed_idle = utils::has_um_wait();
	const auto mixer_wait = [&](u64 deadline, u64 margin, bool urgent)
	{
		if (urgent && timed_idle) ++uwp_audio::totals.protected_waits;
		const auto depth = ringbuffer->get_enqueued_playtime();
		const auto port = polling_port();
		const bool recovering = lbp && group.protect(m_uwp_started_mask, depth);
		const bool audible = margin && cfg.uwp_lbp_media && (writers.last_sound() & m_uwp_started_mask);
		const auto active = audible && depth >= 65'000 && !restarted && !writers.held && !grace.waiting &&
			!m_uwp_queue_pressure && m_uwp_open_mask == m_uwp_started_mask ? m_uwp_started_mask : 0u;
		const bool preventive = margin && cfg.uwp_lbp_media && m_uwp_started_mask &&
			uwp_protected_park::eligible(depth, recovering || audible,
				(m_uwp_started_mask & (m_uwp_started_mask - 1)) != 0,
				port && (single.protect(port) || wake.recent_hazard(deadline)),
				m_uwp_queue_pressure && !recovering);
		const bool regular = margin && !preventive && port == single.port &&
			(uwp_protected_park::regular_stream(infamous, port, single.run, m_uwp_queue_pressure != 0) ||
				(infamous && single.refill_wait(port, depth, m_uwp_near_wrap || m_uwp_queue_pressure)));
		const auto slip = wake.scheduled_wait(deadline, margin, timed_idle, urgent,
			[](bool raise)
			{
#ifdef _WIN32
				// The ordinary mixer and runnable PPU threads both use
				// ABOVE_NORMAL. Never use time-critical priority.
				if (SetThreadPriority(GetCurrentThread(), raise ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL))
					return true;
				if (!raise) thread_ctrl::set_native_priority(+1);
#else
				(void)raise;
#endif
				return false;
			},
			[] { return get_system_time(); }, [](u64 delay) { thread_ctrl::wait_for(delay); },
			[&](u64 delay) { utils::spin_on_cacheline_once(idle_line, 0u, delay); },
			preventive || regular || wake.regular.use(deadline, depth, active));
		if (regular && wake.last_wait == uwp_protected_park::path::preventive)
			uwp_protected_park::audio_detail.regular(slip);
		uwp_protected_park::stats.record(wake.last_wait, slip, depth);
		if (slip >= 2'000)
		{
			// With little reserve left after a callback-sized slip, don't
			// wait for a second late wake to protect normal mixer sleeps.
			const auto resumed = get_system_time();
			wake.regular.observe(resumed, slip, active, wake.last_wait);
			wake.observe(resumed, slip, slip >= 10'000 && ringbuffer->get_enqueued_playtime() < 65'000);
			writer_timing.delayed = true;
			++uwp_audio::totals.late_wakes;
			if (slip >= 10'000) ++uwp_audio::totals.very_late_wakes;
			uwp_audio::totals.wake_loss.fetch_add(static_cast<u32>(std::min<u64>(slip, 60'000'000)), std::memory_order_relaxed);
		}
		uwp_audio::record_delay(uwp_audio::totals.oversleep_peak, slip, &uwp_audio::totals.long_sleeps);
	};
	uwp_audio::run_length empty_run, quiet_run, partial_run;
	const auto finish_grace = [&](u32 written, u64 now)
	{
		partial_write = {};
		const u64 depth = ringbuffer->get_enqueued_playtime();
		if (depth < 30'000) ++uwp_audio::totals.shallow;
		if (cfg.uwp_recovery_enabled)
		{
			uwp_audio::totals.queue_us.fetch_add(depth, std::memory_order_relaxed);
			uwp_audio::record_delay(uwp_audio::totals.queue_peak, depth);
			uwp_audio::totals.queue_samples.fetch_add(1, std::memory_order_relaxed);
			if (m_uwp_queue_pressure) ++uwp_audio::totals.pressure_ticks;
			if (written && !(m_uwp_ahead & written)) ++uwp_audio::totals.no_successor;
			if (media.active)
			{
				if (paced) ++uwp_audio::totals.paced_ticks;
				media.finish(m_uwp_missing_mask, written != 0);
				++uwp_audio::totals.media_ticks;
				if (limited) ++uwp_audio::totals.media_limited;
				if (m_uwp_started_mask & (m_uwp_started_mask - 1)) ++uwp_audio::totals.multi_ticks;
			}
			if (!media.active && grace.starved && (m_uwp_missing_mask & grace.last_written))
				++uwp_audio::totals.starvation_skips;
		}
		if (written && (media.active || mixer_clock.recovery_step) && m_dynamic_period < cfg.audio_block_period)
			++uwp_audio::totals.catchup;
		blanks.advance(m_uwp_started_mask, m_uwp_missing_mask);
		recovery.track(now, cfg.audio_block_period, !written);
		const auto result = grace.finish(written);
		if (result.extended) ++uwp_audio::totals.extended;
		if (result.returned) ++uwp_audio::totals.returned;
		if (result.advanced) ++uwp_audio::totals.advanced;
		if (result.extension) uwp_audio::record_peak(uwp_audio::totals.hold_peak, static_cast<u32>(result.extension));
		partial_run.record(written && m_uwp_missing_mask, uwp_audio::totals.partial_peak);
		empty_run.record(!written, uwp_audio::totals.empty_peak);
		if (!written) quiet_run = {};
		if (result.guarded) ++uwp_audio::totals.guarded;
		if (result.rescued) ++uwp_audio::totals.rescued;
		if (result.attempted) ++uwp_audio::totals.grace_blocks;
		if (result.recovered) ++uwp_audio::totals.recovered_blocks;
	};
#endif
	u32 untouched_expected = 0;

	// A port the game feeds irregularly - the audio port of a movie that has just been started and whose
	// decoder is still spinning up, typically - makes untouched oscillate. Without hysteresis the
	// expectation follows it straight back down, so the next period re-arms the wait below and the thread
	// stalls again, up to partially_untouched_timeout every time. Hold the expectation for a while instead:
	// keeping it high only ever means "I already know that port is quiet, do not wait for it".
	u64 untouched_hold_until = 0;

	// Long enough to outlast the few-period oscillation a decoder produces while it spins up, short enough
	// that a port going quiet for good is noticed promptly.
	const u64 untouched_hold_periods = 340'000 / std::max<u32>(1, cfg.audio_block_period);

	const auto expect_untouched = [&](u32 count)
	{
		if (count >= untouched_expected)
		{
			untouched_expected = count;
			untouched_hold_until = m_counter + untouched_hold_periods;
		}
		else if (m_counter >= untouched_hold_until)
		{
			untouched_expected = count;
		}
	};

	u32 loop_count = 0;

	// Main cellAudio loop
	while (thread_ctrl::state() != thread_state::aborting)
	{
		loop_count++;

#ifdef RPCS3_UWP
		uwp_diagnostics::at(uwp_diagnostics::lane::audio, uwp_diagnostics::unit::audio, 34, __LINE__ + 2);
#endif
		const audio_backend_update update_req = m_update_configuration.observe();
		if (update_req != audio_backend_update::NONE)
		{
			cellAudio.warning("Updating cell_audio_thread configuration");
			{
				std::lock_guard lock{emu_cfg_upd_m};
				cfg.raw = cfg.new_raw;
				m_update_configuration = audio_backend_update::NONE;
			}
			update_config(update_req == audio_backend_update::ALL);
		}

		const bool emu_paused = Emu.IsPaused();
#ifdef RPCS3_UWP
		// A user pause is not a stream teardown. Retain the audio already
		// mixed for the paused scene, including the end of the last line.
		if (emu_paused && cfg.uwp_lbp_media && !m_backend_failed && ringbuffer->get_operational_status())
		{
			repeats.reset();
			phrases.reset();
			steady = {};
			group = {};
			uwp_pacing::update_audio(0, false);
			ringbuffer->suspend_playback();
			m_audio_should_restart = true;
			thread_ctrl::wait_for(10000);
			continue;
		}
#endif
		// Keep the callback stopped until the restart branch below has
		// primed the device ring. The first callback may run inside Play.
		const u64 timestamp = ringbuffer->update(emu_paused || m_backend_failed
#ifdef RPCS3_UWP
			|| (m_audio_should_restart && cfg.uwp_recovery_enabled)
#endif
		);

		if (emu_paused)
		{
			m_audio_should_restart = true;
			ringbuffer->flush();
			thread_ctrl::wait_for(10000);
			continue;
		}

		// TODO: (no idea how much of this is already implemented)
		// The hardware heartbeat interval of libaudio is ~5.3ms.
		// As soon as one interval starts, libaudio waits for ~2.6ms (half of the interval) before it mixes the audio.
		// There are 2 different types of games:
		// - Normal games:
		//     Once the audio was mixed, we send the CELL_AUDIO_EVENT_MIX event and the game can process audio.
		// - Latency sensitive games:
		//     If CELL_AUDIO_EVENTFLAG_BEFOREMIX is specified, we immediately send the CELL_AUDIO_EVENT_MIX event and the game can process audio.
		//     We then have to wait for a maximum of ~2.6ms for cellAudioSendAck and then mix immediately.

		const u64 time_since_last_period = timestamp - m_last_period_end;

		// Handle audio restart
		if (m_audio_should_restart)
		{
			// align to 5.(3)ms on global clock - some games seem to prefer this
			const s64 audio_period_alignment_delta = (timestamp - m_start_time) % cfg.audio_block_period;
			if (audio_period_alignment_delta > cfg.period_comparison_margin)
			{
				thread_ctrl::wait_for(audio_period_alignment_delta - cfg.period_comparison_margin);
			}

			if (cfg.buffering_enabled)
			{
				// Restart algorithm
				cellAudio.trace("restarting audio");
#ifdef RPCS3_UWP
				const bool resuming = cfg.uwp_lbp_media && ringbuffer->get_enqueued_samples() != 0;
				if (cfg.uwp_recovery_enabled)
				{
					grace = {};
					blanks = {};
					wake = {};
					mixer_clock = {};
					media = {};
					handoff = {};
					events = {};
					edges = {};
					event_budget = {};
					polling = {};
					single = {};
					sources = {};
					writers = {};
					writer_timing.reset();
					partial_write = {};
					output_gate = {};
					repeats.reset();
					phrases.reset();
					reserve = {};
					steady = {};
					group = {};
					for (auto& history : m_uwp_history) history.reset();
					previous_missing = 0;
					restarted = 0;
					uwp_pacing::update_audio(0, false);
					media.pictures = uwp_diagnostics::video_decoded.load(std::memory_order_relaxed);
					media.audio = uwp_audio::totals.pcm_ready.load(std::memory_order_relaxed);
					limited = false;
					empty_run = quiet_run = partial_run = {};
					m_uwp_queue_pressure = 0;
					recovery.restart(cfg.desired_buffer_duration, uwp_audio::totals.missing_us.load(), !m_counter,
						resuming ? ringbuffer->get_enqueued_playtime() : UINT64_MAX);
					uwp_audio::totals.target_ms = static_cast<u32>(recovery.target / 1000);
					// Never splice priming silence into an existing stream.
					if (!resuming)
					{
						const u64 limit = recovery.target / cfg.audio_block_period + 1;
						for (u64 i = 0; i < limit && ringbuffer->get_enqueued_playtime() < recovery.target; ++i)
							ringbuffer->enqueue_silence(1, true);
					}
					std::lock_guard lock(mutex);
					m_last_period_end = ringbuffer->get_timestamp();
				}
				else
#endif
				{
					ringbuffer->enqueue_silence(cfg.desired_full_buffers, true);
				}
#ifdef RPCS3_UWP
				if (!resuming)
#endif
					finish_port_volume_stepping();
				m_average_playtime = static_cast<f32>(ringbuffer->get_enqueued_playtime());
				untouched_expected = 0;
			}

			m_audio_should_restart = false;
			continue;
		}

		bool operational = ringbuffer->get_operational_status();

		if (!operational && loop_count % 128 == 0)
		{
			update_config(true);
			operational = ringbuffer->get_operational_status();
		}

		if (ringbuffer->device_changed())
		{
			cellAudio.warning("Default device changed, attempting to switch...");
			update_config(false);

			if (operational != ringbuffer->get_operational_status())
			{
				continue;
			}
		}

		if (!m_backend_failed && !operational)
		{
			cellAudio.error("Backend stopped unexpectedly (likely device change). Attempting to recover...");
			m_backend_failed = true;
		}
		else if (m_backend_failed && operational)
		{
			cellAudio.success("Backend recovered");
			m_backend_failed = false;
		}

		if (!cfg.buffering_enabled)
		{
			const u64 period_end = (m_counter * cfg.audio_block_period) + m_start_time;
			const s64 time_left = period_end - timestamp;

			if (time_left > cfg.period_comparison_margin)
			{
				thread_ctrl::wait_for(time_left - cfg.period_comparison_margin);
				continue;
			}
		}
		else
		{
			const u64 enqueued_samples = ringbuffer->get_enqueued_samples();
			const f32 frequency_ratio = ringbuffer->get_frequency_ratio();
			const u64 enqueued_playtime = ringbuffer->get_enqueued_playtime();
			const u64 enqueued_buffers = enqueued_samples / AUDIO_BUFFER_SAMPLES;

#ifdef RPCS3_UWP
			const auto tags_start = cfg.uwp_recovery_enabled ? get_system_time() : 0;
#endif
			const auto tag_info = count_port_buffer_tags();
#ifdef RPCS3_UWP
			if (m_uwp_starts_seen)
			{
				wake.regular = {};
				events = {};
				edges = {};
				event_budget = {};
				polling = {};
				handoff = {};
				single = {};
				restarted |= m_uwp_starts_seen;
				for (u32 i = 0; i < AUDIO_PORT_COUNT; ++i)
					if (m_uwp_starts_seen & (1u << i)) m_uwp_history[i].reset();
				writers.restart_ports(m_uwp_starts_seen);
				previous_missing &= ~m_uwp_starts_seen;
				media.missing &= ~m_uwp_starts_seen;
				media.repeats = 0;
			}
			if (tags_start) uwp_audio::record_delay(uwp_audio::totals.tag_peak, get_system_time() - tags_start);
#endif
			const u32 active_ports = std::get<0>(tag_info);
			const u32 in_progress  = std::get<1>(tag_info);
			u32 untouched          = std::get<2>(tag_info);
			const u32 incomplete   = std::get<3>(tag_info);

#ifdef RPCS3_UWP
			// Poll tags as usual while the mixer is waiting, without making a
			// single missing stream hold the remaining ports for 4 periods.
			const u64 partial_timeout = untouched < active_ports ?
				uwp_audio::partial_deadline(cfg.audio_block_period, enqueued_playtime) : cfg.partially_untouched_timeout;
#else
			const u64 partial_timeout = cfg.partially_untouched_timeout;
#endif
			// Ratio between the rolling average of the audio period, and the desired audio period
			const f32 average_playtime_ratio = m_average_playtime / cfg.audio_buffer_length;

			// Use the above average ratio to decide how much buffer we should be aiming for
			f32 desired_duration_adjusted = cfg.desired_buffer_duration + (cfg.audio_block_period / 2.0f);
			if (average_playtime_ratio < 1.0f)
			{
				desired_duration_adjusted /= std::max(average_playtime_ratio, 0.25f);
			}

#ifdef RPCS3_UWP
			if (cfg.uwp_recovery_enabled)
			{
				burst_limited = lead_limited = batch_paced = false;
				supply_limited = false;
				const auto before = recovery.target;
				grace.partial.observe(timestamp, time_since_last_period, before);
				recovery.observe(timestamp, enqueued_playtime,
					uwp_audio::totals.missing_us.load(std::memory_order_relaxed), time_since_last_period,
					lbp1_reserve && m_uwp_started_mask && !m_uwp_queue_pressure && !grace.empty_run);
				if (before != recovery.target)
					uwp_audio::totals.target_ms = static_cast<u32>(recovery.target / 1000);
				m_dynamic_period = mixer_clock.period(m_last_period_end, cfg.audio_block_period, enqueued_playtime,
					recovery.target, !grace.empty_run && !m_uwp_queue_pressure);
				// Catch up only from complete slots. Require a complete
				// successor on every port for the fastest refill.
				if (!m_uwp_queue_pressure && !grace.waiting && m_uwp_started_mask && !untouched && !in_progress && !incomplete)
				{
					const bool ahead = (m_uwp_ahead & m_uwp_started_mask) == m_uwp_started_mask;
					m_dynamic_period = mixer_clock.ready_period(cfg.audio_block_period, enqueued_playtime, recovery.target, ahead);
				}
				const u32 at_risk = cfg.uwp_lbp_media ?
					writers.at_risk(m_uwp_missing_mask) & m_uwp_started_mask & ~m_uwp_ahead : 0;
				const bool dormant = cfg.uwp_lbp_media && media.dormant(m_uwp_missing_mask,
					m_uwp_started_mask & ~m_uwp_missing_mask, m_uwp_ahead, at_risk);
				if (cfg.uwp_lbp_media && media.select(timestamp, active_ports,
					uwp_diagnostics::video_decoded.load(std::memory_order_relaxed),
					uwp_audio::totals.pcm_ready.load(std::memory_order_relaxed)))
				{
					// Do not abandon a missing writer after its first block.
					// Workers share the same bounded handoff budget with RSX.
					// Do not divert a graphics wake for a fully supplied
					// block just because its successor is not present yet.
					const bool help = in_progress || (at_risk & m_uwp_missing_mask);
					uwp_pacing::update_audio(help ? get_system_time() : 0, help);
					const bool complete = m_uwp_started_mask && (!untouched || dormant) && !in_progress &&
						!incomplete && !m_uwp_queue_pressure && !m_uwp_near_wrap;
					const bool ahead = (m_uwp_ahead & m_uwp_started_mask) == m_uwp_started_mask;
					paced = uwp_recovery::pace_consumer(m_uwp_polling, m_uwp_queue_pressure != 0,
						media.missing != 0, ahead, enqueued_playtime,
						story_mix && m_uwp_queue_pressure && event_group(timestamp) &&
							m_uwp_missing_mask == m_uwp_open_mask && !m_uwp_ahead && !m_uwp_near_wrap &&
							!wake.recent_hazard(timestamp) && (writer_timing.open || writer_timing.audible));
					const bool supplied_wrap = m_uwp_near_wrap && event_group(timestamp) && !restarted && !untouched &&
						!m_uwp_missing_mask && !in_progress && !incomplete && !m_uwp_queue_pressure && !paced && !writers.held &&
						!grace.waiting && steady.supplied_wrap(story_mix, m_uwp_near_wrap, m_uwp_started_mask,
							m_uwp_ahead, wake.recent_hazard(timestamp));
					auto period = media.period(m_last_period_end, AUDIO_BUFFER_SAMPLES, cfg.audio_sampling_rate,
						enqueued_playtime, uwp_recovery::emergency_capacity(cfg.desired_buffer_duration), complete, ahead, paced,
						lbp2_reserve && supplied_wrap);
					if (steady.wrapped_step && supplied_wrap)
					{
						const auto original = period;
						period = steady.period(period, m_last_period_end, media.due, cfg.audio_block_period,
							m_uwp_started_mask, supplied_wrap);
						supply_limited = period < original;
					}
					limited = m_dynamic_period < period;
					m_dynamic_period = period;
				}
				else if (cfg.uwp_lbp_media)
				{
					if (m_uwp_polling && active_ports == 1)
					{
						const auto port = polling_port();
						const bool ahead = (m_uwp_ahead & m_uwp_started_mask) != 0;
						const bool wrap = m_uwp_near_wrap || m_uwp_queue_pressure;
						const auto hazard = wake.recent_hazard(timestamp);
						m_dynamic_period = uwp_recovery::polling_period(m_dynamic_period, cfg.audio_block_period,
							enqueued_playtime, ahead);
						m_dynamic_period = single.period(port, m_dynamic_period, cfg.audio_block_period,
							enqueued_playtime, wrap, ahead, hazard);
						if (infamous && !grace.waiting && !untouched && !in_progress && !incomplete)
						{
							const auto proposed = m_dynamic_period;
							m_dynamic_period = single.burst_period(port, proposed, cfg.audio_block_period,
								enqueued_playtime, wrap, ahead, hazard);
							m_dynamic_period = single.tail_period(port, m_dynamic_period, cfg.audio_block_period,
								enqueued_playtime, wrap, ahead, m_uwp_lookahead.last_pair, hazard);
							burst_limited = m_dynamic_period > proposed;
							const auto before_lead = m_dynamic_period;
							m_dynamic_period = single.lead_period(port, before_lead, cfg.audio_block_period,
								enqueued_playtime, wrap, ahead, hazard);
							lead_limited = m_dynamic_period > before_lead;
							const auto before_batch = m_dynamic_period;
							m_dynamic_period = single.batch_period(port, before_batch, cfg.audio_block_period,
								enqueued_playtime, wrap || uwp_pacing::signal_pending(), ahead, m_uwp_lookahead.last_pair, hazard);
							batch_paced = m_dynamic_period > before_batch;
							if (port && !restarted && !writers.held && !m_uwp_queue_pressure &&
								!uwp_pacing::signal_pending() && port == single.port && single.run)
							{
								const auto previous = m_dynamic_period;
								m_dynamic_period = uwp_polling_audio::supplied_period(previous, cfg.audio_block_period,
									enqueued_playtime, hazard, m_uwp_lookahead.successors);
								supply_limited = m_dynamic_period > previous;
							}
						}
					}
					// A single polling port can also have a late producer.
					// Use the existing bounded worker hint only for an
					// actual hole with a recently audible writer.
					const bool help = m_uwp_polling && (at_risk & m_uwp_missing_mask) &&
						!m_uwp_near_wrap && !m_uwp_queue_pressure;
					uwp_pacing::update_audio(help ? get_system_time() : 0, help);
				}
				// Do not advance a new hole or an in-progress write early.
				if (m_dynamic_period < cfg.audio_block_period &&
					(m_uwp_queue_pressure || (untouched && !dormant) || in_progress || incomplete))
					m_dynamic_period = cfg.audio_block_period;
			}
			else
#endif
			{
				if (cfg.time_stretching_enabled)
				{
					//  1.0 means exactly as desired
					// <1.0 means not as full as desired
					// >1.0 means more full than desired
					const f32 desired_duration_rate = enqueued_playtime / desired_duration_adjusted;

					// update frequency ratio if necessary
					if (desired_duration_rate < cfg.time_stretching_threshold)
					{
						const f32 normalized_desired_duration_rate = desired_duration_rate / cfg.time_stretching_threshold;

						// change frequency ratio in steps
						const f32 req_time_stretching_step = (normalized_desired_duration_rate + frequency_ratio) / 2.0f;
						if (std::abs(req_time_stretching_step - frequency_ratio) > cfg.time_stretching_step)
						{
							ringbuffer->set_frequency_ratio(req_time_stretching_step);
						}
					}
					else if (frequency_ratio != RESAMPLER_MAX_FREQ_VAL)
					{
						ringbuffer->set_frequency_ratio(RESAMPLER_MAX_FREQ_VAL);
					}
				}

				//  1.0 means exactly as desired
				// <1.0 means not as full as desired
				// >1.0 means more full than desired
				const f32 desired_duration_rate = enqueued_playtime / desired_duration_adjusted;

				if (desired_duration_rate >= 1.0f)
				{
					// more full than desired
					const f32 multiplier = 1.0f / desired_duration_rate;
					m_dynamic_period = cfg.maximum_block_period - static_cast<u64>((cfg.maximum_block_period - cfg.audio_block_period) * multiplier);
				}
				else
				{
					// not as full as desired
					const f32 multiplier = desired_duration_rate * desired_duration_rate; // quite aggressive, but helps more times than it hurts
					m_dynamic_period = cfg.minimum_block_period + static_cast<u64>((cfg.audio_block_period - cfg.minimum_block_period) * multiplier);
				}
			}

			const s64 time_left = m_dynamic_period - time_since_last_period;
			if (time_left > cfg.period_comparison_margin)
			{
#ifdef RPCS3_UWP
				if (cfg.uwp_recovery_enabled)
				{
					mixer_wait(timestamp + time_left, cfg.period_comparison_margin,
						active_ports && wake.urgent(timestamp, enqueued_playtime));
					continue;
				}
#endif
				thread_ctrl::wait_for(time_left - cfg.period_comparison_margin);
				continue;
			}

#ifdef RPCS3_UWP
			if (cfg.uwp_lbp_media)
			{
				// Do not clear the guest slot if the complete PCM block
				// cannot be committed. Only the device drains this ring.
				const bool was_blocked = output_gate.blocked;
				if (output_gate.wait(get_system_time(), ringbuffer->has_block_space(),
					operational && ringbuffer->is_playing()))
				{
					if (!was_blocked) ++uwp_audio::totals.ring_holds;
					uwp_guest_trace::span trace_wait(uwp_guest_trace::audio_ring, [] { return get_system_time(); });
					thread_ctrl::wait_for(1000);
					continue;
				}
			}
#endif
			// Fast path for 0 ports active
			if (active_ports == 0)
			{
				// No need to mix. Keep the guest clock advancing while idle.
				cellAudio.trace("enqueuing silence: no active ports, enqueued_buffers=%llu", enqueued_buffers);
#ifdef RPCS3_UWP
				grace = {};
				wake.regular = {};
				blanks = {};
				mixer_clock = {};
				events = {};
				edges = {};
				event_budget = {};
				polling = {};
				handoff = {};
				single = {};
				sources = {};
				writers = {};
				writer_timing.reset();
				partial_write = {};
				repeats.reset();
				phrases.reset();
				reserve = {};
				steady = {};
				group = {};
				previous_missing = 0;
				uwp_pacing::update_audio(0, false);
				empty_run = quiet_run = partial_run = {};
				if (!lbp || !cfg.uwp_recovery_enabled ||
					uwp_recovery::reserve::idle_silence(enqueued_playtime, cfg.desired_buffer_duration, cfg.audio_block_period))
#endif
					ringbuffer->enqueue_silence();
				untouched_expected = 0;
				advance(timestamp);
				continue;
			}

			// Wait until buffers have been touched
			//cellAudio.error("active=%u, in_progress=%u, untouched=%u, incomplete=%u", active_ports, in_progress, untouched, incomplete);
			bool waited_long_enough = false;

#ifdef RPCS3_UWP
			if (cfg.uwp_recovery_enabled && !media.active && untouched && !g_cfg.audio.disable_sampling_skip &&
				grace.defer(m_uwp_missing_mask, time_since_last_period, cfg.audio_block_period, enqueued_playtime,
					uwp_pacing::signal_pending(), untouched == active_ports, m_uwp_ahead,
					m_uwp_queue_pressure || m_uwp_near_wrap))
			{
				// Re-check the guest data and queue reserve on each poll. Keep
				// this entirely on the mixer thread, away from XAudio callbacks.
				mixer_wait(get_system_time() + 500, 0, true);
				continue;
			}
			// A left-only stream can miss every marker. At the ordinary
			// discard point, check a candidate once before treating it as
			// absent across MIX events. Never shorten an in-progress write.
			const u32 salvage = (media.active || untouched == active_ports) ? m_uwp_missing_mask :
				m_uwp_missing_mask & (grace.partial.candidate | grace.partial.follow);
			if (cfg.uwp_recovery_enabled && salvage && !g_cfg.audio.disable_sampling_skip)
			{
				const u32 before = untouched;
				std::lock_guard lock(mutex);
				for (u32 index = 0; index < ports.size(); ++index)
				{
					const auto& port = ports[index];
					if (!(salvage & (1u << index)) || !current_port(port) ||
						(port.num_channels != 2 && port.num_channels != 8)) continue;
					if (uwp_audio::unmarked_samples(get_buffer(port), port.block_size()))
					{
						m_uwp_missing_mask &= ~(1u << index);
						--untouched;
					}
				}
				if (untouched < before) ++uwp_audio::totals.unmarked;
			}
			// No MIX listener or other playing port depends on our advance.
			// Try one short recheck after the unmarked-sample rescue. The
			// existing writer history backs off after an unsuccessful hold.
			if (cfg.uwp_lbp_media && m_uwp_polling && !media.active && !g_cfg.audio.disable_sampling_skip &&
				untouched && !in_progress)
			{
				const auto now = get_system_time();
				const auto depth = ringbuffer->get_enqueued_playtime();
				const auto port = polling_port();
				const auto hazard = wake.recent_hazard(now);
				const auto earned = single.deadline(port, now, cfg.audio_block_period, depth, hazard);
				auto funded = infamous ? single.funded_deadline(port, now, cfg.audio_block_period, depth, hazard) : 0;
				if (infamous && !earned && !funded)
					funded = single.ring_deadline(port, now, cfg.audio_block_period, depth, hazard);
				const auto supply = infamous && !restarted && (writers.supply_check || (!writers.probed && !earned && !funded)) ?
					single.supply_deadline(port, now, cfg.audio_block_period, depth, hazard) : 0;
				if (writers.check_single(now, depth, m_uwp_open_mask, m_uwp_missing_mask, m_uwp_ahead,
					m_uwp_queue_pressure || m_uwp_near_wrap, uwp_pacing::signal_pending(),
					uwp_continuity::totals, single.protect(port), earned, cfg.audio_block_period, funded, supply))
				{
					uwp_guest_trace::span trace_wait(uwp_guest_trace::audio_writer, [] { return get_system_time(); });
					mixer_wait(std::min<u64>(writers.until, now + 500), 0, true);
					continue;
				}
			}
			// A write can resume just after a long scheduling interruption.
			// The elapsed time since the last MIX is not the time this
			// writer has had to finish. Re-read the clock and device depth
			// after scanning the tags; both may have changed during a stall.
			const bool bounded_partial = (media.active || (cfg.uwp_lbp_media && m_uwp_polling && active_ports == 1)) &&
				!g_cfg.audio.disable_sampling_skip;
			if (bounded_partial && in_progress &&
				partial_write.wait(get_system_time(), m_last_period_end, cfg.audio_block_period,
					ringbuffer->get_enqueued_playtime(), m_uwp_queue_pressure || m_uwp_near_wrap, !media.active))
			{
				uwp_pacing::update_audio(get_system_time(), true);
				++uwp_audio::totals.writing_checks;
				uwp_guest_trace::span trace_wait(uwp_guest_trace::audio_partial, [] { return get_system_time(); });
				mixer_wait(get_system_time() + 500, 0, true);
				continue;
			}
			// Single-port polling uses check_single above exclusively.
			// Decide only after the tag and unmarked-sample checks. Keep
			// the same guest slot and index during retries, with no port
			// lock held and no duplicate notification to the writer.
			if (media.active && bounded_partial && !in_progress)
			{
				const auto now = get_system_time();
				const auto depth = ringbuffer->get_enqueued_playtime();
				auto until = !m_uwp_polling ?
					wake.event_deadline(now, depth, m_uwp_open_mask, m_uwp_missing_mask) :
					polling_group(now) ? polling.deadline(now, depth, cfg.audio_block_period,
						m_uwp_started_mask, m_uwp_missing_mask, m_uwp_ahead) : 0;
				const bool pending = uwp_pacing::signal_pending();
				// The blocked producer can need this very MIX notification.
				// Bound only a completely empty event-driven group during
				// an RSX dependency. Keep shorter reserve limits in effect.
				if (event_group(now) && m_uwp_missing_mask == m_uwp_open_mask && !m_uwp_ahead)
				{
					const auto cap = event_budget.observe(now, m_last_period_end, cfg.audio_block_period, true, pending);
					if (cap && (!until || cap < until)) until = cap;
				}
				if (lbp && (event_group(now) || polling_group(now)))
					until = group.limit(now, depth, cfg.audio_block_period, m_uwp_started_mask, m_uwp_missing_mask,
						!m_uwp_polling, m_uwp_ahead || m_uwp_queue_pressure || m_uwp_near_wrap, until,
						lbp2_reserve && !pending && !wake.recent_hazard(now) && events.retry_ring(m_uwp_started_mask));
				if (m_uwp_lbp1_group && polling_group(now) && !restarted && group.stable >= 8)
					until = handoff.limit(now, depth, m_uwp_lbp1_group, m_uwp_missing_mask,
						m_uwp_ahead || m_uwp_queue_pressure || m_uwp_near_wrap ||
						pending || wake.recent_hazard(now), until);
				// Keep every normal pressure guard and the existing event
				// cadence. Recheck only the current tags, without advancing
				// the index or sending another MIX. Do not stack waits.
				if (lbp2_reserve && m_uwp_queue_pressure && m_uwp_missing_mask && event_group(now) &&
					!writers.probed && !until && !restarted && !incomplete)
				{
					auto audible = writers.last_sound();
					for (u32 i = 0; i < writers.lanes.size(); ++i)
						if (now < writers.lanes[i].retry) audible &= ~(1u << i);
					if (const auto end = group.pressure_limit(now, m_last_period_end + cfg.audio_block_period,
						depth, m_uwp_started_mask, m_uwp_missing_mask, audible, m_uwp_ahead,
						m_uwp_queue_pressure, uwp_mix_delivered, pending || m_uwp_near_wrap || wake.recent_hazard(now)))
					{
						uwp_guest_trace::span trace_wait(uwp_guest_trace::audio_writer, [] { return get_system_time(); });
						mixer_wait(std::min<u64>(end, now + 500), 0, true);
						continue;
					}
				}
				if (writers.check(now, depth, m_uwp_open_mask, m_uwp_missing_mask,
					m_uwp_ahead, m_uwp_queue_pressure || m_uwp_near_wrap,
					pending, uwp_continuity::totals, m_uwp_polling, until))
				{
					grace.waiting |= writers.protect;
					grace.guarded |= writers.protect;
					if (uwp_pacing::demand_driven(uwp_pacing::session_assist.load(std::memory_order_relaxed)))
						uwp_pacing::update_audio(get_system_time(), true);
					uwp_guest_trace::span trace_wait(uwp_guest_trace::audio_writer, [] { return get_system_time(); });
					mixer_wait(get_system_time() + 500, 0, true);
					continue;
				}
			}
			if (cfg.uwp_recovery_enabled && untouched == active_ports && !g_cfg.audio.disable_sampling_skip)
			{
				if (cfg.uwp_lbp_media && !consume_empty_ports(timestamp)) continue;
				// Keep the hole in the detection timeline, never in PCM.
				// A match across it is counted separately from a loop.
				for (u32 i = 0; i < m_uwp_history.size(); ++i)
					if (m_uwp_started_mask & (1u << i))
						m_uwp_history[i].observe(0, false, false, false, uwp_audio::totals);
				finish_media(0);
				finish_grace(0, timestamp);
				++uwp_audio::totals.empty_blocks;
				// Decoder and event-driven streams retain the media clock.
				const auto depth = media.active ? 0 : ringbuffer->get_enqueued_playtime();
				const bool covered = media.active ? (polling.covered || events.covered) :
					grace.bridge(depth, cfg.audio_block_period) ||
					(infamous && writer_timing.open && single.cover_end(polling_port(), m_uwp_ahead != 0,
						m_uwp_queue_pressure || uwp_pacing::signal_pending(), cfg.audio_block_period, depth,
						wake.recent_hazard(timestamp)));
				if (covered)
				{
					// The next queue observation accounts for the borrowed
					// time, including gaps spread across several periods.
					++uwp_audio::totals.bridged;
				}
				else
				{
					++uwp_audio::totals.inserted;
					if (writer_timing.open & m_uwp_started_mask)
						uwp_protected_park::audio_detail.uncovered.fetch_add(1, std::memory_order_relaxed);
					if (edges.missing(ringbuffer->get_current_buffer(), cfg.audio_channels, cfg.audio_sampling_rate, AUDIO_BUFFER_SAMPLES))
					{
						uwp_protected_park::audio_detail.softened.fetch_add(1, std::memory_order_relaxed);
						ringbuffer->enqueue();
					}
					else ringbuffer->enqueue_silence();
				}
				expect_untouched(untouched);
				advance(timestamp, cfg.uwp_lbp_media);
				continue;
			}
#endif
			if (untouched > untouched_expected)
			{
				// Games may sometimes "skip" audio periods entirely if they're falling behind (a sort of "frameskip" for audio)
				// As such, if the game doesn't touch buffers for too long we stop waiting for them
				if (
#ifdef RPCS3_UWP
					cfg.uwp_recovery_enabled ||
#endif
					(untouched == active_ports && time_since_last_period > cfg.fully_untouched_timeout) ||
					(time_since_last_period > partial_timeout) || g_cfg.audio.disable_sampling_skip
				   )
				{
					expect_untouched(untouched);

					if (untouched >= active_ports)
					{
						// There's no audio in any buffer, simply advance time and hope the game recovers
#ifdef RPCS3_UWP
						finish_media(0);
						finish_grace(0, timestamp);
						++uwp_audio::totals.empty_blocks;
#endif
						cellAudio.trace("advancing time: untouched=%u/%u (expected=%u), enqueued_buffers=%llu", untouched, active_ports, untouched_expected, enqueued_buffers);
						advance(timestamp);
						continue;
					}

					// Some ports do hold audio for this period. Advancing without enqueueing would throw that
					// away as well, one block at a time, for as long as a port keeps alternating between
					// touched and untouched. Mix what is there instead: the untouched ports were memset, so
					// they contribute silence, which is exactly what they hold.
					cellAudio.trace("mixing partially untouched buffers: untouched=%u/%u, enqueued_buffers=%llu", untouched, active_ports, enqueued_buffers);
					waited_long_enough = true;
				}
				else
				{
					cellAudio.trace("waiting: untouched=%u/%u (expected=%u), enqueued_buffers=%llu", untouched, active_ports, untouched_expected, enqueued_buffers);
					thread_ctrl::wait_for(1000);
					continue;
				}
			}

			// Fast-path for when there is no audio in the buffers
			// (unreachable once we waited long enough: that path only runs with untouched < active_ports)
			if (untouched == active_ports)
			{
				// There's no audio in the buffers, simply advance time
#ifdef RPCS3_UWP
				finish_media(0);
				finish_grace(0, timestamp);
				++uwp_audio::totals.empty_blocks;
#endif
				cellAudio.trace("enqueuing silence: untouched=%u/%u (expected=%u), enqueued_buffers=%llu", untouched, active_ports, untouched_expected, enqueued_buffers);
				ringbuffer->enqueue_silence();
				expect_untouched(untouched);
				advance(timestamp);
				continue;
			}

			// Wait for buffer(s) to be completely filled
#ifdef RPCS3_UWP
			// Protected writes already had their bounded, queue-aware opportunity
			// above. Do not restart that wait via the older fallback.
			if (!bounded_partial && in_progress > 0 && (!waited_long_enough || time_since_last_period <= cfg.partially_untouched_timeout))
#else
			if (!waited_long_enough && in_progress > 0)
#endif
			{
				cellAudio.trace("waiting: in_progress=%u/%u, enqueued_buffers=%u", in_progress, active_ports, enqueued_buffers);
				thread_ctrl::wait_for(500);
				continue;
			}

			//cellAudio.error("active=%u, untouched=%u, in_progress=%d, incomplete=%d, enqueued_buffers=%u", active_ports, untouched, in_progress, incomplete, enqueued_buffers);

			// Store number of untouched buffers for future reference
			expect_untouched(untouched);

#ifdef RPCS3_UWP
			if (cfg.uwp_recovery_enabled)
			{
				if (infamous && supply_limited && !media.active)
					mixer_clock.paced(m_dynamic_period);
				if (!media.active && m_dynamic_period < mixer_clock.interval)
				{
					mixer_clock.accept(m_dynamic_period);
					++uwp_audio::totals.accelerated;
				}
				finish_grace(m_uwp_started_mask & ~m_uwp_missing_mask, timestamp);
				if (m_uwp_front_mask) ++uwp_audio::totals.front_mix;
				untouched_expected = uwp_recovery::after_mix(untouched_expected, active_ports);
			}
			if (untouched) ++uwp_audio::totals.partial_blocks;
			++uwp_audio::totals.mixed_blocks;
#endif
			// Log if we enqueued untouched/incomplete buffers
			if (untouched > 0 || incomplete > 0)
			{
				cellAudio.trace("enqueueing: untouched=%u/%u (expected=%u), incomplete=%u/%u enqueued_buffers=%llu", untouched, active_ports, untouched_expected, incomplete, active_ports, enqueued_buffers);
			}
		}

		// Mix
		float* buf = ringbuffer->get_current_buffer();
		bool consumed = false;

		switch (cfg.audio_channels)
		{
		case 2:
			switch (cfg.audio_downmix)
			{
			case AudioChannelCnt::SURROUND_7_1:
				consumed = mix<AudioChannelCnt::STEREO, AudioChannelCnt::SURROUND_7_1>(buf, timestamp);
				break;
			case AudioChannelCnt::STEREO:
				consumed = mix<AudioChannelCnt::STEREO, AudioChannelCnt::STEREO>(buf, timestamp);
				break;
			case AudioChannelCnt::SURROUND_5_1:
				consumed = mix<AudioChannelCnt::STEREO, AudioChannelCnt::SURROUND_5_1>(buf, timestamp);
				break;
			}
			break;

		case 6:
			switch (cfg.audio_downmix)
			{
			case AudioChannelCnt::SURROUND_7_1:
				consumed = mix<AudioChannelCnt::SURROUND_5_1, AudioChannelCnt::SURROUND_7_1>(buf, timestamp);
				break;
			case AudioChannelCnt::STEREO:
				consumed = mix<AudioChannelCnt::SURROUND_5_1, AudioChannelCnt::STEREO>(buf, timestamp);
				break;
			case AudioChannelCnt::SURROUND_5_1:
				consumed = mix<AudioChannelCnt::SURROUND_5_1, AudioChannelCnt::SURROUND_5_1>(buf, timestamp);
				break;
			}
			break;

		case 8:
			switch (cfg.audio_downmix)
			{
			case AudioChannelCnt::SURROUND_7_1:
				consumed = mix<AudioChannelCnt::SURROUND_7_1, AudioChannelCnt::SURROUND_7_1>(buf, timestamp);
				break;
			case AudioChannelCnt::STEREO:
				consumed = mix<AudioChannelCnt::SURROUND_7_1, AudioChannelCnt::STEREO>(buf, timestamp);
				break;
			case AudioChannelCnt::SURROUND_5_1:
				consumed = mix<AudioChannelCnt::SURROUND_7_1, AudioChannelCnt::SURROUND_5_1>(buf, timestamp);
				break;
			}
			break;

		default:
			fmt::throw_exception("Unsupported channel count in cell_audio_config: %d", cfg.audio_channels);
		}

#ifdef RPCS3_UWP
		if (cfg.buffering_enabled)
		{
			const bool quiet = uwp_audio::quiet_mix(buf, cfg.audio_buffer_length);
			const bool blank = lbp2_reserve && quiet && media.active && !m_uwp_sound_mask &&
				uwp_recovery::event_gap::blank_partial(m_uwp_started_mask, m_uwp_missing_mask,
					writer_timing.audible | writer_timing.open, m_uwp_ahead, buf, cfg.audio_buffer_length);
			finish_media(m_uwp_sound_mask, quiet ? nullptr : buf, blank);
			if (quiet && m_uwp_missing_mask) ++uwp_audio::totals.partial_quiet;
			quiet_run.record(quiet, uwp_audio::totals.quiet_peak);
			if (quiet) ++uwp_audio::totals.quiet_blocks;
			if (blank && events.covered && events.pressure_span)
			{
				++uwp_audio::totals.partial_covered;
				advance(timestamp, consumed);
				continue;
			}
			if (!media.active && quiet && m_uwp_missing_mask && cfg.uwp_recovery_enabled &&
				blanks.bridge(grace.starved != 0, uwp_pacing::signal_pending(),
					m_uwp_queue_pressure || m_uwp_near_wrap, m_uwp_ahead,
					ringbuffer->get_enqueued_playtime(), buf, cfg.audio_buffer_length))
			{
				// Continue guest time and MIX events. Use only audio already
				// queued instead of adding another completely blank interval.
				++uwp_audio::totals.partial_covered;
				advance(timestamp, consumed);
				continue;
			}
			if (cfg.uwp_recovery_enabled)
				edges.supplied(buf, cfg.audio_channels, cfg.audio_sampling_rate, AUDIO_BUFFER_SAMPLES);
		}
#endif
		// Enqueue
#ifdef RPCS3_UWP
		uwp_diagnostics::at(uwp_diagnostics::lane::audio, uwp_diagnostics::unit::audio, 35, __LINE__ + 2);
#endif
		ringbuffer->enqueue();

		// Advance time
#ifdef RPCS3_UWP
		uwp_diagnostics::at(uwp_diagnostics::lane::audio, uwp_diagnostics::unit::audio, 36, __LINE__ + 2);
#endif
		advance(timestamp, consumed);
	}

	// Destroy ringbuffer
#ifdef RPCS3_UWP
	uwp_diagnostics::at(uwp_diagnostics::lane::audio, uwp_diagnostics::unit::audio, 37, __LINE__ + 2);
#endif
	ringbuffer.reset();

	// Destroy the audio backend on this thread (the one that created it in cfg.reset()).
	// The backend's ctor calls CoInitializeEx here on Windows; releasing it on a different
	// thread (g_fxo->clear() runs on the GUI thread during Kill()) would land the matching
	// CoUninitialize on the GUI thread, draining its OLE reference and silently breaking the
	// main window's file drag&drop. Keep COM init/teardown balanced on this thread.
	cfg.backend.reset();
}

audio_port* cell_audio_thread::open_port()
{
	if (!free_port_count)
	{
		return nullptr;
	}

	const u32 index = --free_port_count;
	auto& port = ports[free_ports[index]];
	port.server_index = free_indices[index];
	port.state = audio_port_state::opened;
	m_front_only_reported[port.number] = false;
	m_periods_without_tag[port.number] = 0;
	m_front_only_port[port.number] = false;
	return &port;
}

error_code cell_audio_thread::allocate_port(ppu_thread& ppu, audio_port& port)
{
	const u32 size = std::max<u32>(0x10000, utils::align(port.size, 0x10000));
	auto* ct = g_ps3_process_info.sdk_ver > 0x21ffff ? &g_fxo->get<lv2_memory_container>() : nullptr;

	for (u64 key = SYS_MMAPPER_MIO_SHM_KEY + 2;; key++)
	{
		if (g_fxo->get<ipc_manager<lv2_memory, u64>>().get(key))
		{
			continue;
		}

		const auto result = lv2_obj::create<lv2_memory>(SYS_SYNC_PROCESS_SHARED, key, SYS_SYNC_NEWLY_CREATED, [&]()
		{
			return make_shared<lv2_memory>(size, 0x10000, 0x200, key, true, ct);
		});

		if (result + 0u == CELL_EEXIST)
		{
			continue;
		}

		if (result)
		{
			close_port(ppu, port);
			return CELL_AUDIO_ERROR_SHAREDMEMORY;
		}

		const u32 memory_id = idm::last_id<lv2_memory>();
		const vm::var<u32> address;
		auto memory = acquire_audio_memory(memory_id);

		if (!memory || sys_mmapper_search_and_map(ppu, shared_area, memory_id, 0x40000, address))
		{
			sys_mmapper_free_shared_memory(ppu, memory_id);
			release_audio_memory(memory);
			close_port(ppu, port);
			return CELL_AUDIO_ERROR_SHAREDMEMORY;
		}

		port_memories[port.number] = std::move(memory);
		port.addr = vm::cast(*address);
		port.mapped = true;
		port.index = vm::cast(shared_address + port.server_index * 16);
		std::memset(port.addr.get_ptr(), 0, size);
#ifdef RPCS3_UWP
		if (cfg.uwp_lbp_media) prepare_lbp_port(port, false);
#endif
		break;
	}

	return CELL_OK;
}

void cell_audio_thread::close_port(ppu_thread& ppu, audio_port& port)
{
	port.state = audio_port_state::closed;
	const vm::var<u32> memory_id;

	if (port.mapped && !sys_mmapper_unmap_shared_memory(ppu, port.addr.addr(), memory_id))
	{
		// an extra mapping can keep the handle alive after the port closes
		sys_mmapper_free_shared_memory(ppu, *memory_id);
	}

	port.mapped = false;
	release_audio_memory(port_memories[port.number]);
	free_ports[free_port_count] = port.number;
	free_indices[free_port_count] = port.server_index;
	free_port_count++;
}

void cell_audio_thread::release_shared_memory(ppu_thread& ppu)
{
	if (--shared_refs || !shared_address)
	{
		return;
	}

	const vm::var<u32> memory_id;

	if (!sys_mmapper_unmap_shared_memory(ppu, shared_address, memory_id))
	{
		sys_mmapper_free_shared_memory(ppu, *memory_id);
	}
}

template <AudioChannelCnt channels, AudioChannelCnt downmix>
bool cell_audio_thread::mix(float* out_buffer, [[maybe_unused]] u64 timestamp)
{
	std::lock_guard lock(mutex);

	AUDIT(out_buffer != nullptr);

	constexpr u32 out_channels = static_cast<u32>(channels);
	constexpr u32 out_buffer_sz = out_channels * AUDIO_BUFFER_SAMPLES;

	const float master_volume = audio::get_volume();

	// Reset out_buffer
	std::memset(out_buffer, 0, out_buffer_sz * sizeof(float));

#ifdef RPCS3_UWP
	m_uwp_sound_mask = 0;
	unsigned ordinal = 0;
#endif
	// mixing
	for (audio_port& port : ports)
	{
		if (!current_port(port)) continue;

		auto buf = get_buffer(port, 0);

		static constexpr float minus_3db = 0.707f; // value taken from https://www.dolby.com/us/en/technologies/a-guide-to-dolby-metadata.pdf
		float m = master_volume;

		// part of cellAudioSetPortLevel functionality
		// spread port volume changes over 13ms
#ifdef RPCS3_UWP
		// cellAudioSetPortLevel holds the same mutex. A block needs only one load.
		// Attribute activity by active port order, without storing samples.
		const bool other = ordinal++ != 0;
		uwp_audio::port_key signature;
		uwp_source_timing::probe source;
		bool has_audio = false, center_used = false;
		bool sides = false, bass = false, muted_input = false;
		bool front = false, center_active = false, different = false;
		const auto measure_front = [&](float left, float right)
		{
			if (!front) front = std::abs(left) > 0.0001f || std::abs(right) > 0.0001f;
			if (front && !different) different = std::abs(left - right) > 0.0001f;
		};
		const auto param = port.level_set.load();
		auto step_volume = [master_volume, &m, param, increment = param.inc](audio_port& channel) mutable
		{
			if (increment != 0.f)
			{
				channel.level = uwp_audio::next_gain(channel.level, param.value, increment);
				if (channel.level == param.value)
				{
					channel.level_set.compare_and_swap(param, {param.value, 0.f});
					increment = 0.f;
				}
			}
			m = channel.level * master_volume;
		};
#else
		auto step_volume = [master_volume, &m](audio_port& port)
		{
			const audio_port::level_set_t param = port.level_set.load();

			if (param.inc != 0.0f)
			{
				port.level += param.inc;
				const bool dec = param.inc < 0.0f;

				if ((!dec && param.value - port.level <= 0.0f) || (dec && param.value - port.level >= 0.0f))
				{
					port.level = param.value;
					port.level_set.compare_and_swap(param, { param.value, 0.0f });
				}
			}

			m = port.level * master_volume;
		};
#endif

		const auto scaled = [&](float value)
		{
			const float sample = value * m;
#ifdef RPCS3_UWP
			if (cfg.uwp_lbp_media)
			{
				const float clean = uwp_audio::finite_sample(sample);
				if (!has_audio && !other) source.observe(value);
				has_audio |= std::abs(clean) > 0.0001f;
				if (m == 0.f && !muted_input) muted_input = std::abs(uwp_audio::finite_sample(value)) > 0.0001f;
				return clean;
			}
#endif
			return sample;
		};

		if (port.num_channels == 2)
		{
			for (u32 out = 0, in = 0; out < out_buffer_sz; out += out_channels, in += 2)
			{
				step_volume(port);

				const float left  = scaled(buf[in + 0]);
				const float right = scaled(buf[in + 1]);
#ifdef RPCS3_UWP
				if (cfg.uwp_lbp_media)
				{
					measure_front(left, right);
					signature.sample(in / 2, left, right);
				}
#endif
				out_buffer[out + 0] += left;
				out_buffer[out + 1] += right;
			}
		}
		else if (port.num_channels == 8)
		{
			for (u32 out = 0, in = 0; out < out_buffer_sz; out += out_channels, in += 8)
			{
				step_volume(port);

				const float left       = scaled(buf[in + 0]);
				const float right      = scaled(buf[in + 1]);
				const float center     = scaled(buf[in + 2]);
				const float low_freq   = scaled(buf[in + 3]);
				const float side_left  = scaled(buf[in + 4]);
				const float side_right = scaled(buf[in + 5]);
				const float rear_left  = scaled(buf[in + 6]);
				const float rear_right = scaled(buf[in + 7]);

#ifdef RPCS3_UWP
				if (cfg.uwp_lbp_media)
				{
					signature.sample(in / 8, left, right);
					if (!sides) sides = std::abs(side_left) > 0.0001f || std::abs(side_right) > 0.0001f ||
						std::abs(rear_left) > 0.0001f || std::abs(rear_right) > 0.0001f;
					if (!bass) bass = std::abs(low_freq) > 0.0001f;
					measure_front(left, right);
					if (!center_active) center_active = std::abs(center) > 0.0001f;
				}
				if constexpr (out_channels == 2 && downmix != AudioChannelCnt::STEREO)
				{
					if (cfg.uwp_lbp_media)
					{
						center_used = center_active;
						out_buffer[out + 0] += uwp_audio::stereo_fold(left, center, side_left, rear_left);
						out_buffer[out + 1] += uwp_audio::stereo_fold(right, center, side_right, rear_right);
						continue;
					}
				}
#endif
				if constexpr (downmix == AudioChannelCnt::STEREO)
				{
					// Don't mix in the lfe as per dolby specification and based on documentation
					const float mid = center * 0.5f;
					out_buffer[out + 0] += left * minus_3db + mid + side_left * 0.5f + rear_left * 0.5f;
					out_buffer[out + 1] += right * minus_3db + mid + side_right * 0.5f + rear_right * 0.5f;
				}
				else if constexpr (downmix == AudioChannelCnt::SURROUND_5_1)
				{
					out_buffer[out + 0] += left;
					out_buffer[out + 1] += right;

					if constexpr (out_channels >= 6) // Only mix the surround channels into the output if surround output is configured
					{
						out_buffer[out + 2] += center;
						out_buffer[out + 3] += low_freq;

						if constexpr (out_channels == 6)
						{
							out_buffer[out + 4] += side_left + rear_left;
							out_buffer[out + 5] += side_right + rear_right;
						}
						else // When using 7.1 ouput, out_buffer[out + 4] and out_buffer[out + 5] are the rear channels, so the side channels need to be mixed into [out + 6] and [out + 7]
						{
							out_buffer[out + 6] += side_left + rear_left;
							out_buffer[out + 7] += side_right + rear_right;
						}
					}
				}
				else
				{
					out_buffer[out + 0] += left;
					out_buffer[out + 1] += right;

					if constexpr (out_channels >= 6) // Only mix the surround channels into the output if surround output is configured
					{
						out_buffer[out + 2] += center;
						out_buffer[out + 3] += low_freq;

						if constexpr (out_channels == 6)
						{
							out_buffer[out + 4] += side_left;
							out_buffer[out + 5] += side_right;
#ifdef RPCS3_UWP
							if (cfg.uwp_lbp_media)
							{
								out_buffer[out + 4] += rear_left;
								out_buffer[out + 5] += rear_right;
							}
#endif
						}
						else
						{
							out_buffer[out + 4] += rear_left;
							out_buffer[out + 5] += rear_right;
							out_buffer[out + 6] += side_left;
							out_buffer[out + 7] += side_right;
						}
					}
				}
			}
		}
		else if (!port.num_channels)
		{
			for (u32 out = 0, in = 0; out < out_buffer_sz; out += out_channels, in++)
			{
				step_volume(port);

				const float sample = scaled(buf[in]);
#ifdef RPCS3_UWP
				if (cfg.uwp_lbp_media && !front) front = std::abs(sample) > 0.0001f;
#endif
				out_buffer[out + 0] += sample;
				out_buffer[out + 1] += sample;
			}
		}
		else
		{
			fmt::throw_exception("Unknown channel count (port=%u, channel=%d)", port.number, port.num_channels);
		}
#ifdef RPCS3_UWP
		if (cfg.uwp_lbp_media)
		{
			if (center_used) ++uwp_audio::totals.center_blocks;
			const bool supplied = !(m_uwp_missing_mask & (1u << port.number));
			if (supplied && !other && !has_audio && port.num_channels) source.record_quiet();
			m_uwp_history[port.number].observe(signature.key, supplied && port.num_channels != 0,
				front && has_audio, other, uwp_audio::totals);
			if (supplied && has_audio)
			{
				if (front) uwp_audio::totals.front_active.fetch_add(1, std::memory_order_relaxed);
				if (center_active) uwp_audio::totals.center_active.fetch_add(1, std::memory_order_relaxed);
				if (different) uwp_audio::totals.stereo_difference.fetch_add(1, std::memory_order_relaxed);
			}
			if (port.num_channels == 8 && supplied)
			{
				++uwp_audio::totals.surround_ports;
				if (sides) ++uwp_audio::totals.side_sound;
				if (bass) ++uwp_audio::totals.bass_sound;
				if (bass && !front && !center_active && !sides) ++uwp_audio::totals.bass_only;
			}
			if (muted_input && !has_audio) ++uwp_audio::totals.muted_sound;
			if (has_audio)
			{
				m_uwp_sound_mask |= 1u << port.number;
				++(other ? uwp_audio::totals.other_sound : uwp_audio::totals.primary_sound);
			}
			if (other && !(m_uwp_missing_mask & (1u << port.number))) ++uwp_audio::totals.other_written;
			if (other && m == 0.0f) ++uwp_audio::totals.other_muted;
		}
#endif
	}

#ifdef RPCS3_UWP
	// A polling producer can write the next block as soon as it sees
	// this index. Never wipe that write from advance() after enqueue.
	if (cfg.uwp_lbp_media) return consume_ports(timestamp);
#endif
	return false;
}

void cell_audio_thread::finish_port_volume_stepping()
{
	std::lock_guard lock(mutex);

	// part of cellAudioSetPortLevel functionality
	for (audio_port& port : ports)
	{
		if (port.state != audio_port_state::started) continue;

		const audio_port::level_set_t param = port.level_set.load();
		port.level = param.value;
		port.level_set.compare_and_swap(param, { param.value, 0.0f });
	}
}

error_code cellAudioInit(ppu_thread& ppu)
{
	cellAudio.warning("cellAudioInit()");

	const std::unique_lock savestate_lock{ g_fxo->get<hle_locks_t>(), std::try_to_lock };

	if (!savestate_lock)
	{
		ppu.state += cpu_flag::again;
		return {};
	}

	auto& g_audio = g_fxo->get<cell_audio>();
	auto lock = lock_audio(g_audio.mutex);

	if (g_audio.init)
	{
		return CELL_AUDIO_ERROR_ALREADY_INIT;
	}

	if (!g_audio.shared_refs++)
	{
		g_audio.shared_address = 0;
		const vm::var<u32> memory_id;
		const auto result = sys_mmapper_allocate_shared_memory(ppu, SYS_MMAPPER_MIO_SHM_KEY, 0x10000, 0x200, memory_id);

		if (result)
		{
			g_audio.release_shared_memory(ppu);

			// mio and audio both release this on an already open handle
			if (result + 0u == CELL_EEXIST)
			{
				g_audio.release_shared_memory(ppu);
				return CELL_AUDIO_ERROR_TRANS_EVENT;
			}

			return result;
		}

		const vm::var<u32> area;
		const vm::var<u32> address;
		auto memory = acquire_audio_memory(*memory_id);

		if (!memory)
		{
			g_audio.release_shared_memory(ppu);
			return CELL_ESRCH;
		}

		auto mapping_result = sys_mmapper_get_shared_memory_area(ppu, 0x20full, +area);

		if (!mapping_result)
		{
			mapping_result = sys_mmapper_search_and_map(ppu, *area, *memory_id, 0x40000, address);
		}

		if (mapping_result)
		{
			sys_mmapper_free_shared_memory(ppu, *memory_id);
			release_audio_memory(memory);
			g_audio.release_shared_memory(ppu);
			return mapping_result;
		}

		g_audio.shared_memory = std::move(memory);
		g_audio.shared_area = *area;
		g_audio.shared_address = *address;
	}
	else
	{
		g_audio.release_shared_memory(ppu);
		return CELL_AUDIO_ERROR_TRANS_EVENT;
	}

	const u32 port_count = g_ps3_process_info.sdk_ver <= 0x35ffff ? CELL_AUDIO_MAX_PORT : CELL_AUDIO_MAX_PORT_2;
	g_audio.free_port_count = port_count;

	for (u32 i = 0; i < AUDIO_PORT_COUNT; i++)
	{
		g_audio.ports[i].state = audio_port_state::closed;
		g_audio.ports[i].mapped = false;
		g_audio.ports[i].number = i;
		// closed ports keep their buffer fields and their slot in the new index mapping
		g_audio.ports[i].index = vm::cast(g_audio.shared_address + g_audio.ports[i].server_index * 16);

		if (i < port_count)
		{
			g_audio.free_ports[i] = port_count - i - 1;
			g_audio.free_indices[i] = port_count - i;
		}
	}

	g_audio.init = 1;
	return CELL_OK;
}

error_code cellAudioQuit(ppu_thread& ppu)
{
	cellAudio.warning("cellAudioQuit()");

	const std::unique_lock savestate_lock{ g_fxo->get<hle_locks_t>(), std::try_to_lock };

	if (!savestate_lock)
	{
		ppu.state += cpu_flag::again;
		return {};
	}

	auto& g_audio = g_fxo->get<cell_audio>();
	auto lock = lock_audio(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	for (auto& port : g_audio.ports)
	{
		if (port.state != audio_port_state::closed)
		{
			g_audio.close_port(ppu, port);
		}
	}

	g_audio.release_shared_memory(ppu);
	release_audio_memory(g_audio.shared_memory);
	// NOTE: Do not clear event queues here. They are handled independently.
	g_audio.init = 0;
	return CELL_OK;
}

error_code cellAudioPortOpen(ppu_thread& ppu, vm::ptr<CellAudioPortParam> audioParam, vm::ptr<u32> portNum)
{
	cellAudio.warning("cellAudioPortOpen(audioParam=*0x%x, portNum=*0x%x)", audioParam, portNum);

	const std::unique_lock savestate_lock{ g_fxo->get<hle_locks_t>(), std::try_to_lock };

	if (!savestate_lock)
	{
		ppu.state += cpu_flag::again;
		return {};
	}

	auto& g_audio = g_fxo->get<cell_audio>();

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (!audioParam || !portNum)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	const u64 num_channels = audioParam->nChannel;
	const u64 num_blocks = audioParam->nBlock;
	const u64 attr = audioParam->attr;

	// check attributes
	if (num_channels != CELL_AUDIO_PORT_2CH &&
		num_channels != CELL_AUDIO_PORT_8CH &&
		num_channels != 0)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	if (num_blocks != 2 &&
		num_blocks != 4 &&
		num_blocks != CELL_AUDIO_BLOCK_8 &&
		num_blocks != CELL_AUDIO_BLOCK_16 &&
		num_blocks != CELL_AUDIO_BLOCK_32)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	// list unsupported flags
	if (attr & CELL_AUDIO_PORTATTR_BGM)
	{
		cellAudio.todo("cellAudioPortOpen(): CELL_AUDIO_PORTATTR_BGM");
	}
	if (attr & CELL_AUDIO_PORTATTR_OUT_SECONDARY)
	{
		cellAudio.todo("cellAudioPortOpen(): CELL_AUDIO_PORTATTR_OUT_SECONDARY");
	}
	if (attr & CELL_AUDIO_PORTATTR_OUT_PERSONAL_0)
	{
		cellAudio.todo("cellAudioPortOpen(): CELL_AUDIO_PORTATTR_OUT_PERSONAL_0");
	}
	if (attr & CELL_AUDIO_PORTATTR_OUT_PERSONAL_1)
	{
		cellAudio.todo("cellAudioPortOpen(): CELL_AUDIO_PORTATTR_OUT_PERSONAL_1");
	}
	if (attr & CELL_AUDIO_PORTATTR_OUT_PERSONAL_2)
	{
		cellAudio.todo("cellAudioPortOpen(): CELL_AUDIO_PORTATTR_OUT_PERSONAL_2");
	}
	if (attr & CELL_AUDIO_PORTATTR_OUT_PERSONAL_3)
	{
		cellAudio.todo("cellAudioPortOpen(): CELL_AUDIO_PORTATTR_OUT_PERSONAL_3");
	}
	if (attr & CELL_AUDIO_PORTATTR_OUT_NO_ROUTE)
	{
		cellAudio.todo("cellAudioPortOpen(): CELL_AUDIO_PORTATTR_OUT_NO_ROUTE");
	}
	if (attr & 0xFFFFFFFFF0EFEFEEULL)
	{
		cellAudio.todo("cellAudioPortOpen(): unknown attributes (0x%llx)", attr);
	}

	// Waiting for VSH and doing some more things
	lv2_sleep(200);

	auto lock = lock_audio(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	// Open audio port
	audio_port* port = g_audio.open_port();

	if (!port)
	{
		return CELL_AUDIO_ERROR_PORT_FULL;
	}

	port->num_channels   = ::narrow<u32>(num_channels);
	port->num_blocks     = ::narrow<u32>(num_blocks);
	port->attr           = attr;
	port->size           = ::narrow<u32>(std::max<u64>(1, num_channels) * num_blocks * AUDIO_BUFFER_SAMPLES * sizeof(f32));
	port->cur_pos        = 0;
	port->global_counter = g_audio.m_counter;
	port->active_counter = 0;
	// Store host time as in consume_ports(). GetPortTimestamp converts it once,
	// including the interval before the very first block.
	port->timestamp      = g_audio.m_last_period_end;

	if (attr & CELL_AUDIO_PORTATTR_INITLEVEL)
	{
		port->level = audioParam->level;
	}
	else
	{
		port->level = 1.0f;
	}

	port->level_set.store({ port->level, 0.0f });

	if (auto result = g_audio.allocate_port(ppu, *port))
	{
		return result;
	}

	*portNum = port->number;
	return CELL_OK;
}

error_code cellAudioGetPortConfig(u32 portNum, vm::ptr<CellAudioPortConfig> portConfig)
{
	cellAudio.trace("cellAudioGetPortConfig(portNum=%d, portConfig=*0x%x)", portNum, portConfig);

	auto& g_audio = g_fxo->get<cell_audio>();

	auto lock = lock_audio(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (!portConfig || portNum >= AUDIO_PORT_COUNT)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	audio_port& port = g_audio.ports[portNum];

	portConfig->readIndexAddr = port.index;

	switch (audio_port_state state = port.state.load())
	{
	case audio_port_state::closed:
		portConfig->status = CELL_AUDIO_STATUS_CLOSE;
		break;
	case audio_port_state::opened:
		portConfig->status = CELL_AUDIO_STATUS_READY;
		break;
	case audio_port_state::started:
		portConfig->status = CELL_AUDIO_STATUS_RUN;
		break;
	default:
		cellAudio.error("Invalid port state (%d: %d)", portNum, static_cast<u32>(state));
		return CELL_AUDIO_ERROR_AUDIOSYSTEM;
	}

	portConfig->nChannel = port.num_channels;
	portConfig->nBlock   = port.num_blocks;
	portConfig->portSize = port.size;
	portConfig->portAddr = port.addr.addr();
	return CELL_OK;
}

error_code cellAudioPortStart(u32 portNum)
{
	cellAudio.warning("cellAudioPortStart(portNum=%d)", portNum);

	auto& g_audio = g_fxo->get<cell_audio>();

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (portNum >= AUDIO_PORT_COUNT)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	// Waiting for VSH
	lv2_sleep(30);

	auto lock = lock_audio(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	auto& port = g_audio.ports[portNum];

	switch (audio_port_state state = port.state)
	{
	case audio_port_state::closed: return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
	case audio_port_state::started: return CELL_AUDIO_ERROR_PORT_ALREADY_RUN;
	case audio_port_state::opened:
#ifdef RPCS3_UWP
		if (g_audio.cfg.uwp_lbp_media)
		{
			g_audio.m_uwp_tags[port.number].clear();
			g_audio.m_uwp_pending_starts |= 1u << port.number;
			port.timestamp = g_audio.m_last_period_end;
			port.global_counter = g_audio.m_counter;
		}
		else
#endif
		{
			std::memset(port.addr.get_ptr(), 0, port.size);
		}
		port.state = audio_port_state::started;
		return CELL_OK;
	default: fmt::throw_exception("Invalid port state (%d: %d)", portNum, static_cast<u32>(state));
	}
}

error_code cellAudioPortClose(ppu_thread& ppu, u32 portNum)
{
	cellAudio.warning("cellAudioPortClose(portNum=%d)", portNum);

	const std::unique_lock savestate_lock{ g_fxo->get<hle_locks_t>(), std::try_to_lock };

	if (!savestate_lock)
	{
		ppu.state += cpu_flag::again;
		return {};
	}

	auto& g_audio = g_fxo->get<cell_audio>();

	auto lock = lock_audio(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (portNum >= AUDIO_PORT_COUNT)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	auto& port = g_audio.ports[portNum];

	if (port.state == audio_port_state::closed)
	{
		return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
	}

	g_audio.close_port(ppu, port);
	return CELL_OK;
}

error_code cellAudioPortStop(ppu_thread& ppu, u32 portNum)
{
	ppu.state += cpu_flag::wait;

	cellAudio.warning("cellAudioPortStop(portNum=%d)", portNum);

	auto& g_audio = g_fxo->get<cell_audio>();

	std::lock_guard lock(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (portNum >= AUDIO_PORT_COUNT)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	switch (audio_port_state state = g_audio.ports[portNum].state.compare_and_swap(audio_port_state::started, audio_port_state::opened))
	{
	case audio_port_state::closed: return CELL_AUDIO_ERROR_PORT_NOT_RUN;
	case audio_port_state::started:
#ifdef RPCS3_UWP
		if (g_audio.cfg.uwp_lbp_media)
		{
			// Discard the cancelled clip now. A later start must respect
			// fresh data written by the game while the port was stopped.
			auto& port = g_audio.ports[portNum];
			g_audio.prepare_lbp_port(port, true);
		}
#endif
		return CELL_OK;
	case audio_port_state::opened: return CELL_AUDIO_ERROR_PORT_NOT_RUN;
	default: fmt::throw_exception("Invalid port state (%d: %d)", portNum, static_cast<u32>(state));
	}
}

error_code cellAudioGetPortTimestamp(u32 portNum, u64 tag, vm::ptr<u64> stamp)
{
	cellAudio.trace("cellAudioGetPortTimestamp(portNum=%d, tag=0x%llx, stamp=*0x%x)", portNum, tag, stamp);

	auto& g_audio = g_fxo->get<cell_audio>();

	auto lock = lock_audio(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (portNum >= AUDIO_PORT_COUNT)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	audio_port& port = g_audio.ports[portNum];

	if (port.state == audio_port_state::closed)
	{
		return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
	}

	if (port.global_counter < tag)
	{
		return CELL_AUDIO_ERROR_TAG_NOT_FOUND;
	}

	const u64 delta_tag = port.global_counter - tag;
	const u64 delta_tag_stamp = delta_tag * g_audio.cfg.audio_block_period;

	// Keep the original estimate before the first commit, after restoring
	// a save, and for older tags outside the recorded window.
	u64 result = get_guest_system_time(port.timestamp - delta_tag_stamp);
#ifdef RPCS3_UWP
	if (g_audio.cfg.uwp_lbp_media)
	{
		if (const auto* committed = g_audio.m_uwp_tags[portNum].find(tag))
		{
			auto& stats = uwp_audio::totals;
			stats.tag_hits.fetch_add(1, std::memory_order_relaxed);
			if (result != *committed)
			{
				stats.tag_corrections.fetch_add(1, std::memory_order_relaxed);
				uwp_audio::record_delay(stats.tag_correction_peak, result > *committed ? result - *committed : *committed - result);
				result = *committed;
			}
		}
	}
#endif
	*stamp = result;

	return CELL_OK;
}

error_code cellAudioGetPortBlockTag(u32 portNum, u64 blockNo, vm::ptr<u64> tag)
{
	cellAudio.trace("cellAudioGetPortBlockTag(portNum=%d, blockNo=0x%llx, tag=*0x%x)", portNum, blockNo, tag);

	auto& g_audio = g_fxo->get<cell_audio>();

	auto lock = lock_audio(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (portNum >= AUDIO_PORT_COUNT)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	audio_port& port = g_audio.ports[portNum];

	if (port.state == audio_port_state::closed)
	{
		return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
	}

	if (blockNo >= port.num_blocks)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	// Apparently no error is returned if tag is null
	*tag = port.global_counter + blockNo - port.cur_pos;

	return CELL_OK;
}

error_code cellAudioSetPortLevel(ppu_thread& ppu, u32 portNum, float level)
{
	ppu.state += cpu_flag::wait;

	cellAudio.trace("cellAudioSetPortLevel(portNum=%d, level=%f)", portNum, level);

	auto& g_audio = g_fxo->get<cell_audio>();

	std::lock_guard lock(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (portNum >= AUDIO_PORT_COUNT)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	audio_port& port = g_audio.ports[portNum];

	if (port.state == audio_port_state::closed)
	{
		return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
	}

	if (level >= 0.0f)
	{
#ifdef RPCS3_UWP
		port.level_set.exchange({ level, uwp_audio::gain_step(port.level, level) });
		if (port.level != level) ++uwp_audio::totals.fades;
#else
		port.level_set.exchange({ level, (port.level - level) / 624.0f });
#endif
	}
	else
	{
		cellAudio.todo("cellAudioSetPortLevel(%d): negative level value (%f)", portNum, level);
	}

	return CELL_OK;
}

static error_code AudioCreateNotifyEventQueue(ppu_thread& ppu, vm::ptr<u32> id, vm::ptr<u64> key, u32 queue_type)
{
	vm::var<sys_event_queue_attribute_t> attr;
	attr->protocol = SYS_SYNC_FIFO;
	attr->type     = queue_type;
	attr->name_u64 = 0;

	for (u64 i = 0; i < MAX_AUDIO_EVENT_QUEUES; i++)
	{
		// Create an event queue "bruteforcing" an available key
		const u64 key_value = 0x80004d494f323221ull + i;

		// This originally reads from a global sdk value set by cellAudioInit
		// So check initialization as well
		const u32 queue_depth = g_fxo->get<cell_audio>().init && g_ps3_process_info.sdk_ver <= 0x35FFFF ? 2 : 8;

		if (CellError res{sys_event_queue_create(ppu, id, attr, key_value, queue_depth) + 0u})
		{
			if (res != CELL_EEXIST)
			{
				return res;
			}
		}
		else
		{
			*key = key_value;
			return CELL_OK;
		}
	}

	return CELL_AUDIO_ERROR_EVENT_QUEUE;
}

error_code cellAudioCreateNotifyEventQueue(ppu_thread& ppu, vm::ptr<u32> id, vm::ptr<u64> key)
{
	cellAudio.warning("cellAudioCreateNotifyEventQueue(id=*0x%x, key=*0x%x)", id, key);

	return AudioCreateNotifyEventQueue(ppu, id, key, SYS_PPU_QUEUE);
}

error_code cellAudioCreateNotifyEventQueueEx(ppu_thread& ppu, vm::ptr<u32> id, vm::ptr<u64> key, u32 iFlags)
{
	cellAudio.warning("cellAudioCreateNotifyEventQueueEx(id=*0x%x, key=*0x%x, iFlags=0x%x)", id, key, iFlags);

	if (iFlags & ~CELL_AUDIO_CREATEEVENTFLAG_SPU)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	const u32 queue_type = (iFlags & CELL_AUDIO_CREATEEVENTFLAG_SPU) ? SYS_SPU_QUEUE : SYS_PPU_QUEUE;
	return AudioCreateNotifyEventQueue(ppu, id, key, queue_type);
}

error_code AudioSetNotifyEventQueue(ppu_thread& ppu, u64 key, u32 iFlags)
{
	auto& g_audio = g_fxo->get<cell_audio>();

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	// Waiting for VSH
	lv2_sleep(20, &ppu);

	// Dirty hack for sound: confirm the creation of _mxr000 event queue by _cellsurMixerMain thread
	constexpr u64 c_mxr000 = 0x8000cafe02460300;

	if (key == c_mxr000 || key == 0)
	{
		const bool has_sur_mixer_thread = idm::select<named_thread<ppu_thread>>([&](u32 id, named_thread<ppu_thread>& test_ppu)
		{
			// Confirm thread existence
			if (id == ppu.id)
			{
				return false;
			}

			const auto ptr = test_ppu.ppu_tname.load();

			if (!ptr)
			{
				return false;
			}

			return *ptr == "_cellsurMixerMain"sv;
		}).ret;

		bool was_mxr000_queue_found = false;

		for (usz count = 0; has_sur_mixer_thread && count < 100; count++)
		{
			if (lv2_event_queue::find(c_mxr000))
			{
				was_mxr000_queue_found = true;
				break;
			}

			if (ppu.is_stopped())
			{
				ppu.state += cpu_flag::again;
				return {};
			}

			(count < 3 ? cellAudio.warning : cellAudio.error)("AudioSetNotifyEventQueue(): Waiting for _mxr000. x%d", count);

			lv2_sleep(50'000, &ppu);
		}

		if (key == 0 && was_mxr000_queue_found)
		{
			// Correct key value argument
			key = c_mxr000;
		}
	}

	std::lock_guard lock(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	auto q = lv2_event_queue::find(key);

	if (!q)
	{
		return CELL_AUDIO_ERROR_TRANS_EVENT;
	}

	for (auto i = g_audio.keys.cbegin(); i != g_audio.keys.cend();) // check for duplicates
	{
		if (i->port == q)
		{
			return CELL_AUDIO_ERROR_TRANS_EVENT;
		}

		if (!lv2_obj::check(i->port))
		{
			// Cleanup, avoid cases where there are multiple ports with the same key
			i = g_audio.keys.erase(i);
		}
		else
		{
			i++;
		}
	}

	// Set unique source associated with the key
	g_audio.keys.push_back
	({
		.start_period = g_audio.event_period,
		.flags = iFlags,
		.source = ((process_getpid() + u64{}) << 32) + lv2_event_port::id_base + (g_audio.key_count++ * lv2_event_port::id_step),
		.ack_timestamp = 0,
		.port = std::move(q)
	});

	g_audio.key_count %= lv2_event_port::id_count;

	return CELL_OK;
}

error_code cellAudioSetNotifyEventQueue(ppu_thread& ppu, u64 key)
{
	ppu.state += cpu_flag::wait;

	cellAudio.warning("cellAudioSetNotifyEventQueue(key=0x%llx)", key);

	return AudioSetNotifyEventQueue(ppu, key, 0);
}

error_code cellAudioSetNotifyEventQueueEx(ppu_thread& ppu, u64 key, u32 iFlags)
{
	ppu.state += cpu_flag::wait;

	cellAudio.todo("cellAudioSetNotifyEventQueueEx(key=0x%llx, iFlags=0x%x)", key, iFlags);

	if (iFlags & (~0u >> 5))
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	return AudioSetNotifyEventQueue(ppu, key, iFlags);
}

error_code AudioRemoveNotifyEventQueue(u64 key, u32 iFlags)
{
	auto& g_audio = g_fxo->get<cell_audio>();

	std::lock_guard lock(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	for (auto i = g_audio.keys.cbegin(); i != g_audio.keys.cend(); i++)
	{
		if (lv2_obj::check(i->port) && i->port->key == key)
		{
			if (i->flags != iFlags)
			{
				break;
			}

			g_audio.keys.erase(i);

			return CELL_OK;
		}
	}

	return CELL_AUDIO_ERROR_TRANS_EVENT;
}

error_code cellAudioRemoveNotifyEventQueue(ppu_thread& ppu, u64 key)
{
	ppu.state += cpu_flag::wait;

	cellAudio.warning("cellAudioRemoveNotifyEventQueue(key=0x%llx)", key);

	return AudioRemoveNotifyEventQueue(key, 0);
}

error_code cellAudioRemoveNotifyEventQueueEx(ppu_thread& ppu, u64 key, u32 iFlags)
{
	ppu.state += cpu_flag::wait;

	cellAudio.todo("cellAudioRemoveNotifyEventQueueEx(key=0x%llx, iFlags=0x%x)", key, iFlags);

	if (iFlags & (~0u >> 5))
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	return AudioRemoveNotifyEventQueue(key, iFlags);
}

error_code cellAudioAddData(u32 portNum, vm::ptr<float> src, u32 samples, float volume)
{
	cellAudio.trace("cellAudioAddData(portNum=%d, src=*0x%x, samples=%d, volume=%f)", portNum, src, samples, volume);

	auto& g_audio = g_fxo->get<cell_audio>();

	auto lock = lock_audio(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (portNum >= AUDIO_PORT_COUNT || !src || !src.aligned() || samples != CELL_AUDIO_BLOCK_SAMPLES)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	const audio_port& port = g_audio.ports[portNum];

	if (!port.num_channels)
	{
		return CELL_OK;
	}

	const auto dst = port.get_vm_ptr();

	volume = std::isfinite(volume) ? std::clamp(volume, -16.f, 16.f) : 0.f;

	for (u32 i = 0; i < samples * port.num_channels; i++)
	{
		dst[i] += src[i] * volume; // mix all channels
	}

	return CELL_OK;
}

error_code cellAudioAdd2chData(u32 portNum, vm::ptr<float> src, u32 samples, float volume)
{
	cellAudio.trace("cellAudioAdd2chData(portNum=%d, src=*0x%x, samples=%d, volume=%f)", portNum, src, samples, volume);

	auto& g_audio = g_fxo->get<cell_audio>();

	auto lock = lock_audio(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (portNum >= AUDIO_PORT_COUNT || !src || !src.aligned() || samples != CELL_AUDIO_BLOCK_SAMPLES)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	const audio_port& port = g_audio.ports[portNum];

	const auto dst = port.get_vm_ptr();

	volume = std::isfinite(volume) ? std::clamp(volume, -16.f, 16.f) : 0.f;

	if (port.num_channels == 2)
	{
		for (u32 i = 0; i < samples; i++)
		{
			dst[i * 2 + 0] += src[i * 2 + 0] * volume; // mix L ch
			dst[i * 2 + 1] += src[i * 2 + 1] * volume; // mix R ch
		}
	}
	else if (port.num_channels == 8)
	{
		for (u32 i = 0; i < samples; i++)
		{
			dst[i * 8 + 0] += src[i * 2 + 0] * volume; // mix L ch
			dst[i * 8 + 1] += src[i * 2 + 1] * volume; // mix R ch
			//dst[i * 8 + 2] += 0.0f; // center
			//dst[i * 8 + 3] += 0.0f; // LFE
			//dst[i * 8 + 4] += 0.0f; // rear L
			//dst[i * 8 + 5] += 0.0f; // rear R
			//dst[i * 8 + 6] += 0.0f; // side L
			//dst[i * 8 + 7] += 0.0f; // side R
		}
	}
	else
	{
		cellAudio.error("cellAudioAdd2chData(portNum=%d): invalid port.channel value (%d)", portNum, port.num_channels);
	}

	return CELL_OK;
}

error_code cellAudioAdd6chData(u32 portNum, vm::ptr<float> src, float volume)
{
	cellAudio.trace("cellAudioAdd6chData(portNum=%d, src=*0x%x, volume=%f)", portNum, src, volume);

	auto& g_audio = g_fxo->get<cell_audio>();

	auto lock = lock_audio(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (portNum >= AUDIO_PORT_COUNT || !src || !src.aligned())
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	const audio_port& port = g_audio.ports[portNum];

	const auto dst = port.get_vm_ptr();

	volume = std::isfinite(volume) ? std::clamp(volume, -16.f, 16.f) : 0.f;

	if (port.num_channels == 8)
	{
		for (u32 i = 0; i < CELL_AUDIO_BLOCK_SAMPLES; i++)
		{
			// Channel order in src is Front Left, Center, Front Right, Surround Left, Surround Right, LFE
			dst[i * 8 + 0] += src[i * 6 + 0] * volume; // mix L ch
			dst[i * 8 + 1] += src[i * 6 + 2] * volume; // mix R ch
			dst[i * 8 + 2] += src[i * 6 + 1] * volume; // mix center
			dst[i * 8 + 3] += src[i * 6 + 5] * volume; // mix LFE
			dst[i * 8 + 4] += src[i * 6 + 3] * volume; // mix rear L
			dst[i * 8 + 5] += src[i * 6 + 4] * volume; // mix rear R
			//dst[i * 8 + 6] += 0.0f; // side L
			//dst[i * 8 + 7] += 0.0f; // side R
		}
	}
	else
	{
		cellAudio.error("cellAudioAdd6chData(portNum=%d): invalid port.channel value (%d)", portNum, port.num_channels);
	}

	return CELL_OK;
}

error_code cellAudioMiscSetAccessoryVolume(ppu_thread& ppu, u32 devNum, float volume)
{
	ppu.state += cpu_flag::wait;

	cellAudio.todo("cellAudioMiscSetAccessoryVolume(devNum=%d, volume=%f)", devNum, volume);

	auto& g_audio = g_fxo->get<cell_audio>();

	std::unique_lock lock(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	// TODO

	return CELL_OK;
}

error_code cellAudioSendAck(ppu_thread& ppu, u64 data3)
{
	ppu.state += cpu_flag::wait;

	cellAudio.trace("cellAudioSendAck(data3=0x%llx)", data3);

	auto& g_audio = g_fxo->get<cell_audio>();

	std::lock_guard lock(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	// TODO: error checks

	for (cell_audio_thread::key_info& k : g_audio.keys)
	{
		if (k.source == data3)
		{
			k.ack_timestamp = get_system_time();
			break;
		}
	}

	return CELL_OK;
}

error_code cellAudioSetPersonalDevice(ppu_thread& ppu, s32 iPersonalStream, s32 iDevice)
{
	ppu.state += cpu_flag::wait;

	cellAudio.todo("cellAudioSetPersonalDevice(iPersonalStream=%d, iDevice=%d)", iPersonalStream, iDevice);

	auto& g_audio = g_fxo->get<cell_audio>();

	std::unique_lock lock(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (iPersonalStream < 0 || iPersonalStream >= 4 ||
		(iDevice != CELL_AUDIO_PERSONAL_DEVICE_PRIMARY && (iDevice < 0 || iDevice >= 5)))
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	// TODO

	return CELL_OK;
}

error_code cellAudioUnsetPersonalDevice(ppu_thread& ppu, s32 iPersonalStream)
{
	ppu.state += cpu_flag::wait;

	cellAudio.todo("cellAudioUnsetPersonalDevice(iPersonalStream=%d)", iPersonalStream);

	auto& g_audio = g_fxo->get<cell_audio>();

	std::unique_lock lock(g_audio.mutex);

	if (!g_audio.init)
	{
		return CELL_AUDIO_ERROR_NOT_INIT;
	}

	if (iPersonalStream < 0 || iPersonalStream >= 4)
	{
		return CELL_AUDIO_ERROR_PARAM;
	}

	// TODO

	return CELL_OK;
}

DECLARE(ppu_module_manager::cellAudio)("cellAudio", []()
{
	REG_FUNC(cellAudio, cellAudioInit);
	REG_FUNC(cellAudio, cellAudioPortClose);
	REG_FUNC(cellAudio, cellAudioPortStop);
	REG_FUNC(cellAudio, cellAudioGetPortConfig);
	REG_FUNC(cellAudio, cellAudioPortStart);
	REG_FUNC(cellAudio, cellAudioQuit);
	REG_FUNC(cellAudio, cellAudioPortOpen);
	REG_FUNC(cellAudio, cellAudioSetPortLevel);
	REG_FUNC(cellAudio, cellAudioCreateNotifyEventQueue);
	REG_FUNC(cellAudio, cellAudioCreateNotifyEventQueueEx);
	REG_FUNC(cellAudio, cellAudioMiscSetAccessoryVolume);
	REG_FUNC(cellAudio, cellAudioSetNotifyEventQueue);
	REG_FUNC(cellAudio, cellAudioSetNotifyEventQueueEx);
	REG_FUNC(cellAudio, cellAudioGetPortTimestamp);
	REG_FUNC(cellAudio, cellAudioAdd2chData);
	REG_FUNC(cellAudio, cellAudioAdd6chData);
	REG_FUNC(cellAudio, cellAudioAddData);
	REG_FUNC(cellAudio, cellAudioGetPortBlockTag);
	REG_FUNC(cellAudio, cellAudioRemoveNotifyEventQueue);
	REG_FUNC(cellAudio, cellAudioRemoveNotifyEventQueueEx);
	REG_FUNC(cellAudio, cellAudioSendAck);
	REG_FUNC(cellAudio, cellAudioSetPersonalDevice);
	REG_FUNC(cellAudio, cellAudioUnsetPersonalDevice);
});
