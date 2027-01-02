// Xbox controller input for the UWP shell, through Windows.Gaming.Input.
//
// RPCS3's XInput pad handler does the button mapping, deadzones and rumble; on UWP it
// calls the XInput-shaped functions below instead of xinput1_x.dll (see uwp_input.h).
// Controllers keep their PS3 port when other controllers connect or leave.

#include "stdafx.h"
#include "uwp_input.h"
#include "uwp_pad_activity.h"
#include "uwp_impact.h"
#include "uwp_couch.h"
#include "uwp_profiles.h"
#include "uwp_lbp_rejoin.h"

#include "Emu/Io/pad_config.h"
#include "Input/xinput_pad_handler.h"
#include "Emu/system_utils.hpp"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Utilities/File.h"
#include "util/logs.hpp"

#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>

#include <array>
#include <cmath>
#include <memory>
#include <mutex>
#include <sstream>
#include <vector>

LOG_CHANNEL(uwp_input_log, "UWPInput");

namespace
{
	// ABI declarations from the Windows SDK (winrt/windows.gaming.input.h, windows.ui.core.h).
	enum gamepad_buttons : UINT32
	{
		gp_menu = 0x1,
		gp_view = 0x2,
		gp_a = 0x4,
		gp_b = 0x8,
		gp_x = 0x10,
		gp_y = 0x20,
		gp_dpad_up = 0x40,
		gp_dpad_down = 0x80,
		gp_dpad_left = 0x100,
		gp_dpad_right = 0x200,
		gp_left_shoulder = 0x400,
		gp_right_shoulder = 0x800,
		gp_left_thumb = 0x1000,
		gp_right_thumb = 0x2000,
	};

	struct gamepad_reading
	{
		UINT64 timestamp;
		UINT32 buttons;
		double left_trigger;
		double right_trigger;
		double left_x;
		double left_y;
		double right_x;
		double right_y;
	};

	struct gamepad_vibration
	{
		double left_motor;
		double right_motor;
		double left_trigger;
		double right_trigger;
	};

	struct IGamepad : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE get_Vibration(gamepad_vibration* value) = 0;
		virtual HRESULT STDMETHODCALLTYPE put_Vibration(gamepad_vibration value) = 0;
		virtual HRESULT STDMETHODCALLTYPE GetCurrentReading(gamepad_reading* value) = 0;
	};

	// Windows.Foundation.Collections.IVectorView<Gamepad*>
	struct IGamepadVectorView : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE GetAt(UINT32 index, IGamepad** item) = 0;
		virtual HRESULT STDMETHODCALLTYPE get_Size(UINT32* size) = 0;
	};

	struct IGamepadStatics : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE add_GamepadAdded(IUnknown*, INT64*) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_GamepadAdded(INT64) = 0;
		virtual HRESULT STDMETHODCALLTYPE add_GamepadRemoved(IUnknown*, INT64*) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_GamepadRemoved(INT64) = 0;
		virtual HRESULT STDMETHODCALLTYPE get_Gamepads(IGamepadVectorView** value) = 0;
	};

	struct IRawGameControllerStatics : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE add_RawGameControllerAdded(IUnknown*, INT64*) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_RawGameControllerAdded(INT64) = 0;
		virtual HRESULT STDMETHODCALLTYPE add_RawGameControllerRemoved(IUnknown*, INT64*) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_RawGameControllerRemoved(INT64) = 0;
		virtual HRESULT STDMETHODCALLTYPE get_RawGameControllers(IInspectable**) = 0;
		virtual HRESULT STDMETHODCALLTYPE FromGameController(IInspectable*, IInspectable**) = 0;
	};

	struct IRawGameController2 : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE get_SimpleHapticsControllers(IInspectable**) = 0;
		virtual HRESULT STDMETHODCALLTYPE get_NonRoamableId(HSTRING*) = 0;
	};

	struct IBackRequestedEventArgs : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE get_Handled(boolean* value) = 0;
		virtual HRESULT STDMETHODCALLTYPE put_Handled(boolean value) = 0;
	};

	// Windows.Foundation.EventHandler<BackRequestedEventArgs*>
	struct IBackRequestedHandler : IUnknown
	{
		virtual HRESULT STDMETHODCALLTYPE Invoke(IInspectable* sender, IBackRequestedEventArgs* args) = 0;
	};

	struct ISystemNavigationManager : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE add_BackRequested(IBackRequestedHandler* handler, INT64* token) = 0;
		virtual HRESULT STDMETHODCALLTYPE remove_BackRequested(INT64 token) = 0;
	};

	struct ISystemNavigationManagerStatics : IInspectable
	{
		virtual HRESULT STDMETHODCALLTYPE GetForCurrentView(ISystemNavigationManager** value) = 0;
	};

	// {8bbce529-d49c-39e9-9560-e47dde96b7c8}
	constexpr GUID IID_IGamepadStatics{0x8bbce529, 0xd49c, 0x39e9, {0x95, 0x60, 0xe4, 0x7d, 0xde, 0x96, 0xb7, 0xc8}};
	constexpr GUID IID_IGameController{0x1baf6522, 0x5f64, 0x42c5, {0x82, 0x67, 0xb9, 0xfe, 0x22, 0x15, 0xbf, 0xbd}};
	constexpr GUID IID_IRawGameControllerStatics{0xeb8d0792, 0xe95a, 0x4b19, {0xaf, 0xc7, 0x0a, 0x59, 0xf8, 0xbf, 0x75, 0x9e}};
	constexpr GUID IID_IRawGameController2{0x43c0c035, 0xbb73, 0x4756, {0xa7, 0x87, 0x3e, 0xd6, 0xbe, 0xa6, 0x17, 0xbd}};
	// {dc52b5ce-bee0-4305-8c54-68228ed683b5}
	constexpr GUID IID_ISystemNavigationManagerStatics{0xdc52b5ce, 0xbee0, 0x4305, {0x8c, 0x54, 0x68, 0x22, 0x8e, 0xd6, 0x83, 0xb5}};
	// {ca821060-002b-526d-8122-982630d7cdbe}
	constexpr GUID IID_IBackRequestedHandler{0xca821060, 0x002b, 0x526d, {0x81, 0x22, 0x98, 0x26, 0x30, 0xd7, 0xcd, 0xbe}};

	template <typename T>
	HRESULT get_factory(const wchar_t* class_name, const GUID& iid, T** out)
	{
		HSTRING_HEADER header;
		HSTRING name;
		if (const HRESULT hr = WindowsCreateStringReference(class_name, static_cast<UINT32>(wcslen(class_name)), &header, &name); FAILED(hr))
			return hr;
		return RoGetActivationFactory(name, iid, reinterpret_cast<void**>(out));
	}

	IUnknown* identity(IGamepad* pad)
	{
		IUnknown* unk = nullptr;
		pad->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&unk));
		if (unk)
			unk->Release(); // The pad keeps it alive; only the pointer value is used.
		return unk;
	}

	struct gamepads
	{
		std::mutex mutex;
		IGamepadStatics* statics = nullptr;
		IRawGameControllerStatics* raw = nullptr;
		uwp_couch::reconnect links{};
		bool init_done = false;
		std::array<IGamepad*, uwp_couch::ports> slots{};
		std::array<DWORD, uwp_couch::ports> packet{};
		std::array<bool, uwp_couch::ports> join_down{};
		uwp_couch::input_gate gate;
		std::array<UINT64, uwp_couch::ports> last_timestamp{};
		u64 last_refresh = 0;

		// Only queried on attachment. A missing interface or ID leaves
		// ordinary pad input available without automatic user selection.
		std::wstring device_id(IGamepad* pad) const
		{
			if (!raw) return {};
			IInspectable* controller = nullptr;
			IInspectable* device = nullptr;
			IRawGameController2* details = nullptr;
			HSTRING value = nullptr;
			std::wstring key;
			if (SUCCEEDED(pad->QueryInterface(IID_IGameController, reinterpret_cast<void**>(&controller))) && controller &&
				SUCCEEDED(raw->FromGameController(controller, &device)) && device &&
				SUCCEEDED(device->QueryInterface(IID_IRawGameController2, reinterpret_cast<void**>(&details))) && details &&
				SUCCEEDED(details->get_NonRoamableId(&value)) && value)
			{
				UINT32 size = 0;
				const auto* data = WindowsGetStringRawBuffer(value, &size);
				if (data && size) key.assign(data, size);
			}
			if (value) WindowsDeleteString(value);
			if (details) details->Release();
			if (device) device->Release();
			if (controller) controller->Release();
			return key;
		}

		// Check for short detachments more frequently in LBP sessions.
		// Caller holds the mutex. Do not infer disconnects from a failed enumeration.
		void refresh()
		{
			if (!init_done)
			{
				init_done = true;
				// The pad thread may not be in an apartment yet; joining the MTA is harmless if it is.
				RoInitialize(RO_INIT_MULTITHREADED);
				if (const HRESULT hr = get_factory(L"Windows.Gaming.Input.Gamepad", IID_IGamepadStatics, &statics); FAILED(hr))
				{
					uwp_input_log.error("Gamepad statics unavailable: 0x%08x", static_cast<u32>(hr));
					statics = nullptr;
				}
				else
				{
					get_factory(L"Windows.Gaming.Input.RawGameController", IID_IRawGameControllerStatics, &raw);
					uwp_input_log.notice("Windows.Gaming.Input ready");
				}
			}

			if (!statics)
				return;

			const u64 now = GetTickCount64();
			if (last_refresh && now - last_refresh < (links.lbp ? 80u : 250u))
				return;
			last_refresh = now;

			IGamepadVectorView* list = nullptr;
			if (FAILED(statics->get_Gamepads(&list)) || !list)
				return;

			UINT32 count = 0;
			if (FAILED(list->get_Size(&count)))
			{
				list->Release();
				return;
			}

			std::array<IGamepad*, 8> current{};
			static_assert(uwp_couch::ports <= current.size());
			const UINT32 n = std::min<UINT32>(count, static_cast<UINT32>(current.size()));
			// A transient enumeration failure is not a real disconnect. Keep
			// stable assignments until the next complete snapshot.
			for (UINT32 i = 0; i < n; i++)
			{
				if (FAILED(list->GetAt(i, &current[i])) || !current[i] || !identity(current[i]))
				{
					for (auto* pad : current)
						if (pad) pad->Release();
					list->Release();
					return;
				}
			}
			list->Release();

			// Drop controllers that are gone.
			for (u32 s = 0; s < slots.size(); s++)
			{
				if (!slots[s])
					continue;

				bool found = false;
				for (UINT32 i = 0; i < n; i++)
					found = found || (current[i] && identity(current[i]) == identity(slots[s]));

				if (!found)
				{
					uwp_input_log.notice("Controller %u disconnected", s + 1);
					slots[s]->Release();
					slots[s] = nullptr;
					if (links.lbp && s)
					{
						links.vacant[s] = true;
						uwp_pad_activity::note_link(uwp_pad_activity::link::dropped);
						uwp_lbp_rejoin::physical(s, false);
					}
					++packet[s];
					gate.require_release(s);
					if (!links.lbp && uwp_profiles::signed_in(s)) links.hold(s, now);
					join_down[s] = false;
					uwp_profiles::clear_join(s);
				}
			}

			std::array<bool, 8> fresh{};
			std::array<std::wstring, 8> keys{};
			bool changed = false;
			for (UINT32 i = 0; i < n; i++)
			{
				if (!current[i])
					continue;

				bool known = false;
				for (IGamepad* slot : slots)
					known = known || (slot && identity(slot) == identity(current[i]));

				if (known) continue;
				fresh[i] = changed = true;
				keys[i] = device_id(current[i]);
			}
			if (changed)
			{
				const auto plan = links.place(slots, fresh, keys, now);
				for (UINT32 i = 0; i < n; ++i)
				{
					const auto [s, returning, replacement, by_slot] = plan[i];
					if (s >= slots.size()) continue;
					slots[s] = std::exchange(current[i], nullptr);
					last_timestamp[s] = 0;
					++packet[s];
					join_down[s] = false;
					if (links.playing) gate.require_release(s);
					links.hold_until[s] = 0;
					if (links.lbp && s)
					{
						uwp_pad_activity::note_link(uwp_pad_activity::link::connected);
						if (returning) uwp_pad_activity::note_link(uwp_pad_activity::link::exact);
						if (by_slot) uwp_pad_activity::note_link(uwp_pad_activity::link::vacancy);
						// A known different ID, an ambiguous replacement or a
						// new slot needs a new manual selection.
						if (!returning && (!by_slot || (replacement && !keys[i].empty())))
							uwp_lbp_rejoin::changed(s);
						uwp_lbp_rejoin::physical(s, true);
					}
					if (links.lbp && links.ids[s].empty() && !keys[i].empty())
						uwp_profiles::ambiguous_device(keys[i]);
					uwp_profiles::connected(s, returning, uwp_profiles::now_ms(), replacement, links.ids[s], by_slot);
					uwp_input_log.notice("Controller %u connected, same session match %u", s + 1, unsigned(returning));
				}
			}
			for (auto* pad : current)
				if (pad) pad->Release();
			if (links.watch_input)
				for (unsigned i = 0; i < slots.size(); ++i)
					if (slots[i]) uwp_pad_activity::note(i, uwp_pad_activity::attached);
		}

		IGamepad* get(DWORD index)
		{
			if (index >= slots.size())
				return nullptr;
			refresh();
			return slots[index];
		}
	};

	gamepads& get_gamepads()
	{
		static gamepads s_pads;
		return s_pads;
	}

	SHORT to_thumb(double v)
	{
		return static_cast<SHORT>(std::clamp(v, -1.0, 1.0) * 32767.0);
	}

	BYTE to_trigger(double v)
	{
		return static_cast<BYTE>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0));
	}

	struct back_handler final : IBackRequestedHandler
	{
		LONG refs = 1;

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
		{
			if (riid == __uuidof(IUnknown) || riid == IID_IBackRequestedHandler || riid == __uuidof(IAgileObject))
			{
				*out = static_cast<IBackRequestedHandler*>(this);
				AddRef();
				return S_OK;
			}
			*out = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const LONG r = InterlockedDecrement(&refs);
			if (!r)
				delete this;
			return r;
		}
		HRESULT STDMETHODCALLTYPE Invoke(IInspectable*, IBackRequestedEventArgs* args) override
		{
			// B is the PS3's circle button; without this the console leaves the app.
			if (args)
				args->put_Handled(true);
			return S_OK;
		}
	};
}

namespace
{
	// Scripted button presses on controller 1 for remote test runs (LocalState/autopress).
	// Times count from the moment the game starts running (after its PPU code is compiled).
	struct press
	{
		u64 start_ms;
		u64 end_ms;   // repeat: last start time; single press: same as start_ms
		u64 period_ms; // 0 = single press
		u64 hold_ms;
		WORD buttons;
	};

	struct press_script
	{
		std::vector<press> presses;
		u64 base_ms = 0; // GetTickCount64 when the game was first seen running
		DWORD packet = 0;
		WORD last = 0;
	};

	press_script s_script;

	WORD button_from_name(const std::string& name)
	{
		static const std::pair<const char*, WORD> names[]
		{
			{"cross", XINPUT_GAMEPAD_A}, {"circle", XINPUT_GAMEPAD_B}, {"square", XINPUT_GAMEPAD_X},
			{"triangle", XINPUT_GAMEPAD_Y}, {"start", XINPUT_GAMEPAD_START}, {"select", XINPUT_GAMEPAD_BACK},
			{"up", XINPUT_GAMEPAD_DPAD_UP}, {"down", XINPUT_GAMEPAD_DPAD_DOWN}, {"left", XINPUT_GAMEPAD_DPAD_LEFT},
			{"right", XINPUT_GAMEPAD_DPAD_RIGHT}, {"l1", XINPUT_GAMEPAD_LEFT_SHOULDER}, {"r1", XINPUT_GAMEPAD_RIGHT_SHOULDER},
			{"l3", XINPUT_GAMEPAD_LEFT_THUMB}, {"r3", XINPUT_GAMEPAD_RIGHT_THUMB},
		};
		WORD result = 0;
		std::stringstream parts(name);
		for (std::string part; std::getline(parts, part, '+');)
		{
			for (const auto& [n, b] : names)
				if (part == n)
					result |= b;
		}
		return result;
	}

	// Buttons the script holds right now; 0 when none. Caller holds the gamepads mutex.
	WORD scripted_buttons()
	{
		if (s_script.presses.empty())
			return 0;
		const u64 now = GetTickCount64();
		if (!s_script.base_ms)
		{
			if (!Emu.IsRunning())
				return 0;
			s_script.base_ms = now;
			uwp_input_log.notice("Scripted presses start now (%u entries)", s_script.presses.size());
		}

		const u64 t = now - s_script.base_ms;
		WORD held = 0;
		for (const press& p : s_script.presses)
		{
			if (t < p.start_ms || t > p.end_ms + p.hold_ms)
				continue;
			const u64 offset = p.period_ms ? (t - p.start_ms) % p.period_ms : t - p.start_ms;
			if (offset < p.hold_ms && (!p.period_ms || t - offset <= p.end_ms))
				held |= p.buttons;
		}

		if (held != s_script.last)
		{
			uwp_input_log.notice("Scripted buttons at %.1f s: 0x%04x", t / 1000.0, held);
			s_script.last = held;
			s_script.packet++;
		}
		return held;
	}
}

void uwp_input_load_script(const std::string& path)
{
	fs::file f(path);
	if (!f)
		return;

	gamepads& pads = get_gamepads();
	std::lock_guard lock(pads.mutex);
	s_script = {};

	// Lines: "<seconds> <button>[+button] [hold ms]" or
	// "repeat <from s> <to s> <every s> <button>[+button] [hold ms]". # starts a comment.
	std::stringstream lines(f.to_string());
	for (std::string line; std::getline(lines, line);)
	{
		line = line.substr(0, line.find('#'));
		std::stringstream words(line);
		std::string first;
		if (!(words >> first))
			continue;

		press p{};
		std::string button;
		double from = 0, to = 0, every = 0;
		u64 hold = 150;
		bool ok = false;
		if (first == "repeat")
		{
			ok = static_cast<bool>(words >> from >> to >> every >> button) && every > 0;
			p.period_ms = static_cast<u64>(every * 1000);
		}
		else
		{
			from = to = std::strtod(first.c_str(), nullptr);
			ok = static_cast<bool>(words >> button);
		}
		words >> hold;
		p.start_ms = static_cast<u64>(from * 1000);
		p.end_ms = static_cast<u64>(to * 1000);
		p.hold_ms = std::max<u64>(hold, 50);
		p.buttons = button_from_name(button);
		if (!ok || !p.buttons || p.end_ms < p.start_ms)
		{
			uwp_input_log.error("autopress: ignoring line '%s'", line);
			continue;
		}
		s_script.presses.push_back(p);
	}
	uwp_input_log.notice("autopress: %u scripted presses on controller 1 (%s)", s_script.presses.size(), path);
}

void uwp_input_session(bool playing, unsigned game)
{
	auto& pads = get_gamepads();
	std::lock_guard lock(pads.mutex);
	if (playing && pads.links.playing) return;
	if (playing)
	{
		// The launcher reads all controllers directly. Its only pad may
		// still be P2 from a previous game that lost P1. Never promote a
		// guest during play or guess between several connected players.
		pads.last_refresh = 0;
		pads.refresh();
		const unsigned from = uwp_couch::reconnect::sole_guest(pads.slots);
		if (from < uwp_couch::ports && uwp_couch::swap_slots(pads.slots, pads.packet, pads.last_timestamp, 0, from))
		{
			pads.links.ids[0] = std::move(pads.links.ids[from]);
			pads.join_down[0] = pads.join_down[from] = false;
			pads.gate.require_release(0);
			pads.gate.require_release(from);
			uwp_input_log.notice("Using sole controller P%u as P1 at game start", from + 1);
		}
	}
	pads.links.session(playing, pads.slots, game);
	std::array<unsigned, uwp_couch::ports> mapping{};
	if (pads.links.lbp)
		for (unsigned i = 1; i < mapping.size(); ++i)
			mapping[i] = uwp_couch::mapped_controller(i + 1);
	uwp_lbp_rejoin::begin(pads.links.lbp, mapping);
	uwp_profiles::reset_links(pads.links.lbp);
	if (pads.links.lbp)
	{
		const auto now = uwp_profiles::now_ms();
		for (unsigned i = 1; i < pads.slots.size(); ++i)
			if (pads.slots[i])
			{
				uwp_lbp_rejoin::physical(i, true);
				uwp_profiles::connected(i, false, now, false, pads.links.ids[i]);
			}
	}
}

void uwp_input_menu_capture(bool open)
{
	auto& pads = get_gamepads();
	std::lock_guard lock(pads.mutex);
	if (pads.gate.menu == open) return;
	pads.gate.set_menu(open);
	if (pads.links.lbp) uwp_lbp_rejoin::capture(open);
	for (auto& packet : pads.packet) ++packet;
	pads.join_down.fill(false);
	uwp_profiles::clear_joins();
}

DWORD WINAPI uwp_xinput_get_state(DWORD user_index, XINPUT_STATE* state)
{
	gamepads& pads = get_gamepads();
	std::lock_guard lock(pads.mutex);

	IGamepad* pad = pads.get(user_index);
	const auto filter = [&](XINPUT_GAMEPAD& g)
	{
		pads.gate.apply(user_index, g, XINPUT_GAMEPAD_START | XINPUT_GAMEPAD_BACK,
			!g_cfg.io.lock_overlay_input_to_player_one.get() || user_index == 0);
	};
	if (user_index == 0 && state && !s_script.presses.empty())
	{
		// Scripted presses on controller 1, merged with the real controller if one is there.
		const WORD scripted = scripted_buttons();
		gamepad_reading r{};
		if (pad && SUCCEEDED(pad->GetCurrentReading(&r)) && r.timestamp != pads.last_timestamp[0])
		{
			pads.last_timestamp[0] = r.timestamp;
			pads.packet[0]++;
		}
		*state = {};
		state->Gamepad.wButtons = scripted;
		if (pad)
		{
			const auto map = [&](UINT32 from, WORD to) { if (r.buttons & from) state->Gamepad.wButtons |= to; };
			map(gp_a, XINPUT_GAMEPAD_A);
			map(gp_b, XINPUT_GAMEPAD_B);
			map(gp_x, XINPUT_GAMEPAD_X);
			map(gp_y, XINPUT_GAMEPAD_Y);
			map(gp_menu, XINPUT_GAMEPAD_START);
			map(gp_view, XINPUT_GAMEPAD_BACK);
			map(gp_dpad_up, XINPUT_GAMEPAD_DPAD_UP);
			map(gp_dpad_down, XINPUT_GAMEPAD_DPAD_DOWN);
			map(gp_dpad_left, XINPUT_GAMEPAD_DPAD_LEFT);
			map(gp_dpad_right, XINPUT_GAMEPAD_DPAD_RIGHT);
			state->Gamepad.sThumbLX = to_thumb(r.left_x);
			state->Gamepad.sThumbLY = to_thumb(r.left_y);
			state->Gamepad.sThumbRX = to_thumb(r.right_x);
			state->Gamepad.sThumbRY = to_thumb(r.right_y);
		}
		filter(state->Gamepad);
		state->dwPacketNumber = pads.packet[0] + s_script.packet;
		return ERROR_SUCCESS;
	}

	if (!state || user_index >= pads.slots.size()) return ERROR_DEVICE_NOT_CONNECTED;
	gamepad_reading r{};
	if (!pad || FAILED(pad->GetCurrentReading(&r)))
	{
		if (pads.links.lbp && user_index && pad)
			uwp_pad_activity::note_link(uwp_pad_activity::link::read_failed);
		if (pads.links.watch_input)
			uwp_pad_activity::note(user_index, pad ? uwp_pad_activity::failed : uwp_pad_activity::missing);
		if (pads.links.lbp || pads.links.ids[user_index].empty() || !uwp_profiles::signed_in(user_index) ||
			!pads.links.hold(user_index, GetTickCount64())) return ERROR_DEVICE_NOT_CONNECTED;
		// The physical device may already be unreadable before refresh()
		// reports its removal. Never replay its last buttons or sticks.
		pads.gate.require_release(user_index);
		pads.join_down[user_index] = false;
		*state = {};
		state->dwPacketNumber = ++pads.packet[user_index];
		return ERROR_SUCCESS;
	}
	pads.links.hold_until[user_index] = 0;

	if (r.timestamp != pads.last_timestamp[user_index])
	{
		pads.last_timestamp[user_index] = r.timestamp;
		pads.packet[user_index]++;
	}

	XINPUT_GAMEPAD& g = state->Gamepad;
	g = {};
	const auto map = [&](UINT32 from, WORD to) { if (r.buttons & from) g.wButtons |= to; };
	map(gp_dpad_up, XINPUT_GAMEPAD_DPAD_UP);
	map(gp_dpad_down, XINPUT_GAMEPAD_DPAD_DOWN);
	map(gp_dpad_left, XINPUT_GAMEPAD_DPAD_LEFT);
	map(gp_dpad_right, XINPUT_GAMEPAD_DPAD_RIGHT);
	map(gp_menu, XINPUT_GAMEPAD_START);
	map(gp_view, XINPUT_GAMEPAD_BACK);
	map(gp_left_thumb, XINPUT_GAMEPAD_LEFT_THUMB);
	map(gp_right_thumb, XINPUT_GAMEPAD_RIGHT_THUMB);
	map(gp_left_shoulder, XINPUT_GAMEPAD_LEFT_SHOULDER);
	map(gp_right_shoulder, XINPUT_GAMEPAD_RIGHT_SHOULDER);
	map(gp_a, XINPUT_GAMEPAD_A);
	map(gp_b, XINPUT_GAMEPAD_B);
	map(gp_x, XINPUT_GAMEPAD_X);
	map(gp_y, XINPUT_GAMEPAD_Y);
	// The Xbox button belongs to the console; PS is View + Menu (the XInput handler's default combo).
	g.bLeftTrigger = to_trigger(r.left_trigger);
	g.bRightTrigger = to_trigger(r.right_trigger);
	g.sThumbLX = to_thumb(r.left_x);
	g.sThumbLY = to_thumb(r.left_y);
	g.sThumbRX = to_thumb(r.right_x);
	g.sThumbRY = to_thumb(r.right_y);
	const bool activity = pads.links.watch_input && uwp_pad_activity::nonneutral(g);
	if (pads.links.watch_input)
	{
		uwp_pad_activity::note(user_index, uwp_pad_activity::polled);
		if (activity) uwp_pad_activity::note(user_index, uwp_pad_activity::active);
	}
	filter(g);
	if (activity)
	{
		const auto event = uwp_pad_activity::nonneutral(g) ? uwp_pad_activity::passed :
			pads.gate.menu ? uwp_pad_activity::captured : uwp_pad_activity::held;
		uwp_pad_activity::note(user_index, event);
	}
	// Only a Start that actually reaches the game can suggest a local
	// user. Shell navigation and held resume buttons must not do so.
	const bool menu = (g.wButtons & XINPUT_GAMEPAD_START) != 0;
	if (pads.links.lbp && user_index)
	{
		if (user_index == 1) uwp_pad_activity::note_link(uwp_pad_activity::link::p2);
		if (menu) uwp_pad_activity::note_link(uwp_pad_activity::link::start);
		if (uwp_pad_activity::nonneutral(g)) uwp_pad_activity::note_link(uwp_pad_activity::link::active);
	}
	if (menu && !pads.join_down[user_index] && !(g.wButtons & XINPUT_GAMEPAD_BACK))
		uwp_profiles::start_pressed(user_index, uwp_profiles::now_ms());
	pads.join_down[user_index] = menu;
	state->dwPacketNumber = pads.packet[user_index];
	return ERROR_SUCCESS;
}

DWORD WINAPI uwp_xinput_set_state(DWORD user_index, XINPUT_VIBRATION* vibration)
{
	gamepads& pads = get_gamepads();
	std::lock_guard lock(pads.mutex);

	IGamepad* pad = pads.get(user_index);
	if (!pad || !vibration)
		return ERROR_DEVICE_NOT_CONNECTED;

	gamepad_vibration v{};
	v.left_motor = vibration->wLeftMotorSpeed / 65535.0;
	v.right_motor = vibration->wRightMotorSpeed / 65535.0;
	const auto ticket = uwp_impact::events.request(user_index, vibration->wLeftMotorSpeed || vibration->wRightMotorSpeed);
	const auto hr = pad->put_Vibration(v);
	if (ticket) uwp_impact::events.returned(ticket, SUCCEEDED(hr));
	return SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
}

DWORD WINAPI uwp_xinput_get_battery_information(DWORD user_index, BYTE, XINPUT_BATTERY_INFORMATION* info)
{
	gamepads& pads = get_gamepads();
	std::lock_guard lock(pads.mutex);

	if (!info)
		return ERROR_BAD_ARGUMENTS;

	// Battery level isn't read yet: report connected pads as wired (full).
	const bool connected = pads.get(user_index) != nullptr || (user_index == 0 && !s_script.presses.empty());
	info->BatteryType = connected ? BATTERY_TYPE_WIRED : BATTERY_TYPE_DISCONNECTED;
	info->BatteryLevel = connected ? BATTERY_LEVEL_FULL : BATTERY_LEVEL_EMPTY;
	return connected ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
}

void uwp_input_attach_view()
{
	ISystemNavigationManagerStatics* statics = nullptr;
	if (const HRESULT hr = get_factory(L"Windows.UI.Core.SystemNavigationManager", IID_ISystemNavigationManagerStatics, &statics); FAILED(hr))
	{
		uwp_input_log.error("SystemNavigationManager unavailable: 0x%08x", static_cast<u32>(hr));
		return;
	}

	ISystemNavigationManager* nav = nullptr;
	if (const HRESULT hr = statics->GetForCurrentView(&nav); FAILED(hr) || !nav)
	{
		uwp_input_log.error("GetForCurrentView failed: 0x%08x", static_cast<u32>(hr));
		statics->Release();
		return;
	}

	auto* handler = new back_handler();
	INT64 token = 0;
	const HRESULT hr = nav->add_BackRequested(handler, &token);
	uwp_input_log.notice("Back button handler: 0x%08x", static_cast<u32>(hr));
	handler->Release();
	nav->Release();
	statics->Release();
}

uwp_couch::pads uwp_couch::read()
{
	auto& state = get_gamepads();
	std::lock_guard lock(state.mutex);
	state.refresh();
	pads result{};
	for (unsigned i = 0; i < ports; ++i)
	{
		gamepad_reading r{};
		if (state.slots[i] && SUCCEEDED(state.slots[i]->GetCurrentReading(&r)))
			result[i] = {true, r.right_trigger > 0.6, (r.buttons & (gp_view | gp_menu)) == (gp_view | gp_menu)};
	}
	return result;
}

unsigned uwp_couch::mapped_controller(unsigned number)
{
	// LBP numbers PS3 ports from one. Resolve a custom XInput layout
	// before using that number to look up the actual gamepad.
	if (number < 2 || number > ports) return number;
	const auto& player = *g_cfg_input.player[number - 1];
	if (player.handler != pad_handler::xinput) return ports + 1;
	return uwp_profiles::pad_number(player.device.to_string());
}

bool uwp_couch::swap_controllers(unsigned a, unsigned b)
{
	auto& state = get_gamepads();
	std::lock_guard lock(state.mutex);
	state.refresh();
	if (!swap_slots(state.slots, state.packet, state.last_timestamp, a, b)) return false;
	std::swap(state.links.ids[a], state.links.ids[b]);
	if (!state.slots[b]) state.links.ids[b].clear();
	state.links.hold_until[a] = state.links.hold_until[b] = 0;
	state.links.vacant[a] = state.links.vacant[b] = false;
	if (state.links.lbp)
	{
		uwp_lbp_rejoin::changed(a);
		uwp_lbp_rejoin::changed(b);
	}
	// Require a neutral reading before either swapped pad sends input.
	state.gate.require_release(a);
	state.gate.require_release(b);
	state.join_down[a] = state.join_down[b] = false;
	uwp_profiles::forget_slot(a);
	uwp_profiles::forget_slot(b);
	uwp_profiles::connected(a, false, 0, false, state.links.ids[a]);
	uwp_profiles::connected(b, false, 0, false, state.links.ids[b]);
	uwp_profiles::clear_joins();
	return true;
}

static void bind_default_pad(cfg_player& player, xinput_pad_handler& xinput, unsigned port)
{
	player.handler.set(pad_handler::xinput);
	player.device.from_string(fmt::format("XInput Pad #%u", port + 1));
	player.buddy_device.from_string("");
	xinput.init_config(&player.config);
}

// Explicit repair for older single-pad profiles. Preserve existing assignments
// and any custom mappings, including a slot already claimed by another player.
unsigned uwp_couch::enable_missing()
{
	// The pause menu may be open. Don't replace the running game's bindings.
	auto config = std::make_unique<cfg_input>();
	if (!config->load("", g_cfg_input_configs.default_config, true))
		return 0;

	xinput_pad_handler xinput;
	unsigned added = 0;
	for (unsigned i = 1; i < ports; ++i)
	{
		auto& player = *config->player[i];
		if (player.handler != pad_handler::null)
			continue;
		const auto device = fmt::format("XInput Pad #%u", i + 1);
		bool taken = false;
		for (const auto* other : config->player)
			if (other->handler == pad_handler::xinput &&
				(other->device.to_string() == device || other->buddy_device.to_string() == device))
				taken = true;
		if (taken)
			continue;
		bind_default_pad(player, xinput, i);
		++added;
	}
	if (added)
		config->save("", g_cfg_input_configs.default_config);
	return added;
}

void uwp_input_default_config()
{
	const std::string path = rpcs3::utils::get_input_config_dir() + g_cfg_input_configs.default_config + ".yml";
	static_assert(uwp_couch::ports <= g_cfg_input.player.size());

	// Earlier builds wrote the file with every button binding empty (the XInput handler's
	// defaults were never applied) or with every pad on Null, so the XMB got no input. Rewrite those.
	if (fs::is_file(path))
	{
		if (!g_cfg_input.load("", g_cfg_input_configs.default_config, true))
			return;
		if (!g_cfg_input.player[0]->config.cross.to_string().empty())
		{
			// Only migrate an exact copy of the stock four-pad configuration.
			// Custom layouts can opt in via Controllers > Enable unused player slots.
			for (unsigned i = uwp_couch::legacy_ports; i < uwp_couch::ports; ++i)
				if (g_cfg_input.player[i]->handler != pad_handler::null) return;
			auto stock = std::make_unique<cfg_input>();
			stock->from_default();
			xinput_pad_handler xinput;
			for (unsigned i = 0; i < uwp_couch::legacy_ports; ++i)
				bind_default_pad(*stock->player[i], xinput, i);
			fs::file before{path};
			if (!before || before.to_string() != stock->to_string()) return;
		}
		else
			uwp_input_log.warning("Input config has no button bindings, rewriting it: %s", path);
	}

	g_cfg_input.from_default();
	xinput_pad_handler xinput;
	for (unsigned i = 0; i < uwp_couch::ports; ++i)
		bind_default_pad(*g_cfg_input.player[i], xinput, i);
	g_cfg_input.save("", g_cfg_input_configs.default_config);
	uwp_input_log.notice("Wrote default input config with %u controllers: %s", uwp_couch::ports, path);
}
