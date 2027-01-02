#pragma once

#include "uwp_couch.h"
#include "uwp_lbp_rows.h"
#include "uwp_lbp_card.h"
#include "uwp_pad_activity.h"
#include <chrono>
#include <mutex>
#include <memory>

namespace uwp_lbp_rejoin
{
	using uwp_lbp_rows::menu;
	using uwp_lbp_rows::signature;
	using uwp_lbp_rows::matches;
	using uwp_couch::ports;
	using ms = std::uint64_t;
	using event = uwp_pad_activity::link;
	using uwp_pad_activity::note_link;
	using uwp_pad_activity::stage;
	using uwp_pad_activity::checkpoint;
	using uwp_pad_activity::seek;
	using uwp_pad_activity::record;
	using uwp_pad_activity::route_stage;
	using uwp_pad_activity::routes;
	enum class key : unsigned { none, release, up, down, cross };

	// LBP draws the list itself. A route is a series of recognized rows,
	// never a timestamped recording of the player's input. Only advance
	// one row at a time. Never confirm an unrecognized selection.
	struct route
	{
		signature title{};
		menu alternate{};
		key hint{};
		std::array<signature, 17> rows{};
		std::array<key, 17> direction{};
		std::array<bool, 17> skipped{};
		unsigned count{}, actor = ports;
		bool card{};

		unsigned find(const signature& name) const
		{
			for (unsigned i = 0; i < count; ++i)
				if (matches(name, rows[i])) return i;
			return count;
		}
		void visit(const menu& view, key move, bool gap)
		{
			if (move != key::none && hint == key::none) hint = move;
			const auto prior = find(view.name);
			if (prior < count) { count = prior + 1; return; }
			if (move == key::none || count == rows.size()) count = 0;
			if (!count) title = view.heading;
			else
			{
				direction[count - 1] = move;
				skipped[count - 1] = gap;
			}
			rows[count++] = view.name;
		}
	};
	struct guest
	{
		bool online{}, pending{}, left{}, returning{};
		route learned{};
	};
	struct dialog
	{
		menu last{};
		menu second{};
		signature from{}, origin{};
		route trail{};
		unsigned stable{}, absent{}, owner{}, moves{};
		key moving{}, next{}, travel{};
		bool automatic{}, sent{}, manual{}, stopped{}, awaiting_scroll{};
		bool gap{}, card{}, interrupted{}, repeated{}, searching{}, reversed{}, retried{};
		ms since{}, frame_at{}, issued{}, motion_at{}, heading_at{}, queued{};
		unsigned actor = ports;
		std::array<ms, ports> neutral{};
		std::array<bool, ports> busy{};
		bool switched{}, transferring{}, trial_move{};
		// The joining pad can be read by LBP without operating the
		// returned menu. Use the existing second opportunity on the
		// other eligible pad, never two simultaneous confirmations.
		// Require a recent, neutral game poll after the first attempt.
		bool switch_actor(ms now, const std::array<bool, ports>& release)
		{
			if (!automatic || switched || interrupted || !owner || (actor && actor != owner)) return false;
			const unsigned peer = actor ? 0 : owner;
			if (release[actor] || release[peer] || busy[peer] || neutral[peer] <= (issued ? issued : queued) ||
				now < neutral[peer] || now - neutral[peer] > 100) return false;
			actor = peer;
			switched = transferring = true;
			return true;
		}
		void stop(bool timeout = false)
		{
			if (automatic && timeout) { record(seek::expired); routes.note(route_stage::timeout, owner); }
			if (!stopped) note_link(timeout ? event::timeout : event::fallback);
			stopped = true;
			automatic = false;
			manual = sent = false;
			transferring = false;
			next = key::none;
		}
	};

	struct session
	{
		std::array<guest, ports> players{};
		std::array<bool, ports> release{}, was_cross{};
		std::array<key, ports> held{};
		dialog screen{};
		bool paused{};

		// Consume this return, not just the current picture of the menu.
		// A fade or a pause after a timeout must not send another Cross.
		// Leave the guest pending so a manual choice can still be learned.
		void stop_assist(bool timeout = false, bool uncertain_choice = false)
		{
			if (screen.automatic && screen.owner && screen.owner < ports)
			{
				auto& g = players[screen.owner];
				g.returning = false;
				// A player manually confirming the old, stable target has
				// not selected a new name. An unknown row cannot inherit it.
				const auto& saved = g.learned;
				const bool same = screen.stable >= 2 && saved.count &&
					matches(screen.last.heading, saved.title) &&
					matches(screen.last.name, saved.rows[saved.count - 1]);
				if (screen.sent || (uncertain_choice && !same)) g.learned = {};
			}
			screen.stop(timeout);
		}
		void reset_dialog() { screen = {}; }
		void pause(bool value)
		{
			if (value && screen.automatic && screen.sent) stop_assist();
			paused = value;
			reset_dialog();
		}
		void forget(unsigned p)
		{
			if (!p || p >= ports) return;
			players[p] = {};
			if (screen.owner == p || !screen.owner) reset_dialog();
		}
		void status(unsigned p, bool online)
		{
			if (!p || p >= ports) return;
			auto& g = players[p];
			if (online == g.online) return;
			g.online = g.pending = online;
			was_cross[p] = release[p] = false;
			held[p] = key::none;
			if (!online)
			{
				if (screen.manual && screen.owner == p && screen.absent) finish();
				g.left = true;
				g.returning = false;
				note_link(event::gone);
				if (screen.owner == p || !screen.owner) reset_dialog();
			}
			else
			{
				g.returning = g.left && g.learned.count;
				if (g.returning) checkpoint(stage::rearmed);
				if (g.left) note_link(event::back);
				g.left = false;
			}
		}
		// If a controller has already left and come back, choose only
		// its own previously confirmed list. Only a single pending
		// guest may claim a choice made by another player.
		unsigned pending(unsigned actor, bool returning) const
		{
			unsigned found = 0;
			for (unsigned i = 1; i < ports; ++i)
			{
				const auto& g = players[i];
				if (!g.pending || !g.online || (actor && actor != i) || (returning && !g.returning)) continue;
				if (found) return 0;
				found = i;
			}
			return found;
		}
		bool wanted() const
		{
			if (paused) return false;
			for (const auto& g : players) if (g.pending) return true;
			return false;
		}
		void finish()
		{
			auto& d = screen;
			if (!d.stopped && d.owner && (d.sent || d.manual))
			{
				auto& g = players[d.owner];
				if (d.sent)
				{
					checkpoint(stage::response);
					record(seek::dismissed);
					routes.note(route_stage::dismissed, d.owner);
				}
				if (d.manual && d.trail.count)
				{
					// An already joined player may help choose a guest. That
					// never authorizes replay on an unrelated player's pad.
					d.trail.actor = d.actor ? d.owner : 0;
					d.trail.card = d.card;
					if (d.trail.alternate.ready) record(seek::alternate_saved);
					g.learned = d.trail;
					routes.note(route_stage::learned, d.owner);
					note_link(event::learned);
				}
				g.pending = g.returning = false;
			}
			reset_dialog();
		}
		// Return true to keep the last gameplay frame visible while
		// the guest is actually offline/rejoining inside LBP. This
		// never stops guest rendering, input sampling or diagnostics.
		bool observe(const menu& view, ms now, bool card = false, const menu* other = nullptr)
		{
			if (!wanted()) return false;
			auto& d = screen;
			if (d.transferring && (!view.ready || d.card != card || !matches(view.heading, d.last.heading) ||
				!matches(view.name, d.last.name)))
			{
				stop_assist();
			}
			if (!view.found)
			{
				if (!d.since)
				{
					const auto owner = pending(0, true);
					if (view.heading.ink && owner && owner == pending(0, false) &&
						matches(view.heading, players[owner].learned.title))
					{
						if (!d.heading_at) d.heading_at = now;
						return now <= d.heading_at + 250;
					}
					d.heading_at = 0;
					return false;
				}
				d.stable = 0;
				d.next = key::none;
				if (d.sent) d.interrupted = true;
				++d.absent;
				// Do not let a missing layer during a scroll leak the
				// picker to the TV or issue a blind press during the gap.
				if (d.automatic && !d.sent && now <= d.frame_at + (d.issued ? 260 : 150) && now <= d.since + 3800)
					return true;
				if (d.automatic && !d.sent)
				{
					record(seek::lost);
					stop_assist();
				}
				if (d.absent >= 2) { finish(); return false; }
				return d.automatic && d.sent;
			}
			if (!d.since)
			{
				note_link(event::menu);
				d.since = now ? now : 1;
				d.owner = pending(0, true);
				d.automatic = d.owner && d.owner == pending(0, false);
				if (!d.automatic) d.owner = 0;
			}
			d.absent = 0;
			d.frame_at = now;
			if (d.automatic && (now > d.since + 3800 || (d.issued && now > d.issued + 550)))
				stop_assist(true);
			if ((d.manual || d.sent) && now > d.issued + 550) stop_assist(true);
			if (!view.ready)
			{
				checkpoint(stage::incomplete);
				d.stable = 0;
				d.next = key::none;
				if (d.sent) d.interrupted = true;
				if (d.automatic && !d.issued && !d.moves && now > d.since + 500) stop_assist(true);
				return d.automatic;
			}
			if (d.stable && d.card == card && matches(view.heading, d.last.heading) && matches(view.name, d.last.name))
				++d.stable;
			else
			{
				// While the stick is held, a row can be visible for just
				// one frame. Remember the gap, never that unstable label.
				if (!d.automatic && d.stable == 1 && d.trail.count && d.moving != key::none &&
					matches(d.last.heading, d.trail.title) && !matches(d.last.name, d.trail.rows[d.trail.count - 1]))
					d.gap = true;
				d.stable = 1;
				if (d.sent) d.interrupted = true;
				d.card = card;
				d.next = key::none;
				d.last = view;
			}
			// Only retain an independent read that was stable on the same
			// two frames as the user's choice. Discard it on any row change.
			if (!d.automatic && !d.manual)
			{
				if (d.stable >= 2 && other && other->ready && d.second.ready &&
					matches(other->heading, d.second.heading) && matches(other->name, d.second.name))
					d.trail.alternate = *other;
				else d.trail.alternate.ready = false;
				if (other && other->ready) d.second = *other;
				else d.second.ready = false;
			}
			if (d.stable < 2) return d.automatic;
			if (d.sent)
			{
				// An opening animation can consume the first press. Only an
				// uninterrupted, still-identical menu may receive one more,
				// after release. Never send it through a transition.
				if (!d.automatic || d.interrupted || d.repeated || d.stable < 7 || now < d.issued + 280 ||
					d.actor >= ports || release[d.actor] || d.owner != pending(0, false))
					return d.automatic;
				d.switch_actor(now, release);
				d.sent = false;
				d.repeated = true;
				d.issued = 0;
			}
			if (d.manual)
			{
				// A fast press during animation can precede the next
				// highlight. Never learn the row it just moved away from.
				if (matches(view.heading, d.trail.title) && matches(view.name, d.trail.rows[d.trail.count - 1]))
					return false;
				stop_assist();
			}
			note_link(event::stable);
			checkpoint(stage::label);
			if (d.trail.count && !matches(view.heading, d.trail.title))
			{
				stop_assist();
				d.trail.count = 0;
			}
			if (!d.trail.count || !matches(view.name, d.trail.rows[d.trail.count - 1]))
			{
				d.trail.visit(view, now <= d.motion_at + 600 ? d.moving : key::none, d.gap);
				d.gap = false;
				d.awaiting_scroll = false;
			}
			if (d.awaiting_scroll && d.stable >= 4 && now >= d.motion_at + 250)
				d.awaiting_scroll = false; // Tried to scroll at the end of the list.
			if (!d.automatic) return false;
			const auto& saved = players[d.owner].learned;
			const unsigned cursor = saved.find(view.name);
			if (!matches(view.heading, saved.title) || d.owner != pending(0, false))
			{
				checkpoint(!matches(view.heading, saved.title) ? stage::wrong_heading : stage::no_owner);
				stop_assist();
				return false;
			}
			if (d.actor == ports) d.actor = saved.actor;
			if (d.actor && d.actor != d.owner) { stop_assist(); return false; }
			// A glyph can be close to the last frame without being close
			// to the saved row. Require both reads to agree on the target
			// before keeping a queued movement or confirming the choice.
			if (!matches(d.last.heading, saved.title) ||
				((cursor + 1 == saved.count) != (saved.find(d.last.name) + 1 == saved.count)))
			{
				d.stable = 1;
				d.last = view;
				d.next = key::none;
				return true;
			}
			if (d.next != key::none)
			{
				// Some menus don't request data from the original pad at
				// all. An undelivered action may move only after repeated
				// reads of the same row and no input from that pad.
				if (d.stable >= 7 && now >= d.queued + 250 && !d.busy[d.actor] && d.neutral[d.actor] < d.queued)
					d.switch_actor(now, release);
				return true;
			}
			// An initial highlight can be entirely absent from the learned
			// route. The route gives direction hints, never permission to
			// confirm. Only the actual saved destination can receive Cross.
			if (cursor + 1 == saved.count)
			{
				if (d.issued && !d.searching && d.stable < 3 && saved.find(d.from) + 1 != cursor) return true;
				d.issued = 0;
				d.next = key::cross;
				d.queued = now;
				record(seek::target);
				note_link(event::candidate);
				return true;
			}
			if (d.moves >= 36) { record(seek::budget); stop_assist(); return false; }
			if (d.issued && matches(view.name, d.from))
			{
				// The opening fade can swallow a movement. Allow one
				// released retry, then handle a clamped end of the list.
				if (now < d.issued + 225 || d.stable < 4 || release[d.actor]) return true;
				record(seek::stalled);
				if (!d.retried)
				{
					d.retried = true;
					d.switch_actor(now, release);
					record(seek::retried);
				}
				else
				{
					if (d.reversed) { record(seek::exhausted); stop_assist(); return false; }
					// At a clamped end neither port can advance the list.
					// Start the opposite direction on the original pad.
					if (d.trial_move)
					{
						d.switched = d.trial_move = false;
						d.actor = saved.actor;
					}
					d.searching = d.reversed = true;
					d.travel = d.travel == key::down ? key::up : key::down;
					d.origin = view.name;
					record(seek::reversed);
				}
			}
			else
			{
				if (d.issued)
				{
					record(seek::advanced);
					d.trial_move = false;
					d.retried = false;
					if (matches(view.name, d.origin)) { record(seek::wrapped); stop_assist(); return false; }
				}
				else if (!d.moves) d.origin = view.name;
				if (cursor == saved.count)
				{
					if (!d.moves && d.stable < 3) return true;
					checkpoint(stage::wrong_row);
					if (d.moves) checkpoint(stage::missing_intermediate);
					record(seek::unfamiliar);
					d.searching = true;
				}
				if (!d.searching) d.travel = saved.direction[cursor];
				if (d.travel == key::none) d.travel = saved.hint == key::up ? key::up : key::down;
			}
			d.issued = 0;
			d.next = d.travel;
			d.queued = now;
			note_link(event::candidate);
			return true;
		}

		key input(unsigned p, bool cross, bool circle, bool up, bool down, bool other, ms now)
		{
			if (p >= ports) return key::none;
			const bool previously_down = std::exchange(was_cross[p], cross);
			const bool pressed = cross && !previously_down;
			const key direction = up != down ? (up ? key::up : key::down) : key::none;
			const bool motion = std::exchange(held[p], direction) != direction;
			const bool lifting = std::exchange(release[p], false);
			const key idle = lifting ? key::release : key::none;
			auto& d = screen;
			if (paused || !d.since || d.absent || now < d.frame_at || now > d.frame_at + 100) return idle;
			if (p && !players[p].online) return idle;
			const bool physical = circle || other || up || down || cross;
			if (d.automatic && d.owner)
			{
				if (p && p != d.owner)
				{
					if (cross || circle)
					{
						record(seek::interrupted);
						stop_assist(false, cross);
					}
					return idle;
				}
				if (physical) d.busy[p] = true;
				else if (!lifting) d.neutral[p] = now;
				const auto actor = d.actor == ports ? players[d.owner].learned.actor : d.actor;
				if (p != actor)
				{
					// A moving host can keep playing but cannot be borrowed.
					// A real confirmation or cancellation takes precedence.
					if (circle || cross || (p && (up || down)) || (d.transferring && physical))
					{
						record(seek::interrupted);
						stop_assist(false, cross);
					}
					return idle;
				}
				if (d.transferring && physical)
				{
					record(seek::interrupted);
					stop_assist(false, cross);
					return idle;
				}
			}
			if (d.sent)
			{
				if (cross || circle || up || down)
				{
					record(seek::interrupted);
					stop_assist(false, true);
				}
				else if (other) d.interrupted = true;
				return idle;
			}
			if (d.manual && !circle) return idle;
			// A held Start from the join gesture can span the first
			// frame of the menu. Wait for a clean poll before assisting.
			if (other && !circle && !up && !down && !cross) return idle;
			if (circle || other || up || down || cross)
			{
				if (d.automatic) { record(seek::interrupted); stop_assist(false, cross); }
				if (circle) { stop_assist(); d.manual = false; return idle; }
				if (up != down)
				{
					checkpoint(stage::scrolling);
					d.moving = direction;
					d.motion_at = now;
					if (motion)
					{
						if (d.awaiting_scroll) d.gap = true;
						d.awaiting_scroll = true;
					}
				}
				// The player can accept the new row before releasing the
				// stick. Never learn a direction edge or a pending scroll.
				const bool settled = (!up && !down) || (up != down && !motion && d.stable >= 3);
				if (pressed && !other && settled && !d.awaiting_scroll && d.stable >= 2 && d.trail.count &&
					!d.sent && !d.manual && (d.owner = pending(p && players[p].pending ? p : 0, false)))
				{
					d.actor = p;
					d.manual = true;
					d.stopped = false;
					d.issued = now;
					routes.note(route_stage::manual, p);
					note_link(event::selected);
				}
				else if (pressed) checkpoint(stage::unsettled);
				return idle;
			}
			if (lifting || !d.automatic || d.stopped || p != d.actor || d.next == key::none ||
				!d.owner || d.owner != pending(0, false) || !players[d.owner].returning) return idle;
			const auto action = std::exchange(d.next, key::none);
			if (std::exchange(d.transferring, false))
			{
				d.trial_move = action != key::cross;
				routes.note(route_stage::switched, d.owner);
			}
			if (action == key::cross)
			{
				d.sent = true;
				routes.note(route_stage::automatic, p);
				record(seek::confirmed);
				note_link(event::accept);
			}
			else
			{
				d.from = d.last.name;
				++d.moves;
				note_link(event::step);
			}
			release[p] = true;
			d.issued = now;
			return action;
		}
	};

	inline ms now_ms()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	// The input, game and render threads never call into one another
	// while holding this lock. Keep image analysis outside the lock.
	inline std::mutex mutex;
	inline std::unique_ptr<session> current;
	inline std::atomic<bool> active{};
	inline std::array<unsigned, ports> mapping{};
	struct connection
	{
		bool known{}, attached{}, confirmed{};
	};
	inline std::array<connection, ports> physical_state{};
	inline std::uint64_t generation{};

	inline bool enabled() { return active.load(std::memory_order_acquire); }
	inline void begin(bool lbp, const std::array<unsigned, ports>& controllers = {})
	{
		std::lock_guard lock(mutex);
		++generation;
		mapping = {};
		physical_state = {};
		current.reset();
		if (lbp)
		{
			current = std::make_unique<session>();
			// on_run can precede the loaded XInput configuration. Reserve
			// explicit assignments first, then fill unclaimed stock ports.
			std::array<unsigned, ports + 1> uses{};
			for (auto slot : controllers) if (slot >= 2 && slot <= ports) ++uses[slot];
			for (unsigned p = 1; p < ports; ++p)
			{
				const unsigned slot = controllers[p];
				if (slot >= 2 && slot <= ports)
				{
					if (uses[slot] == 1) mapping[p] = slot;
				}
				else if (slot != 1 && !uses[p + 1]) mapping[p] = p + 1;
				checkpoint(!mapping[p] ? stage::conflict :
					mapping[p] == slot ? stage::configured : stage::direct_slot);
			}
		}
		active.store(lbp, std::memory_order_release);
	}
	inline void capture(bool open)
	{
		std::lock_guard lock(mutex);
		++generation;
		if (current) current->pause(open);
	}
	// A shell profile assignment can change while a player stays online.
	// Drop only its stored menu route. Never manufacture a connection
	// transition or inject an input to make a running character change.
	inline void clear_profile(unsigned physical)
	{
		if (!physical || physical >= ports) return;
		std::lock_guard lock(mutex);
		if (!current) return;
		++generation;
		for (unsigned p = 1; p < ports; ++p)
		{
			if (mapping[p] != physical + 1) continue;
			auto& g = current->players[p];
			g.returning = false;
			g.learned = {};
			if (current->screen.owner == p || !current->screen.owner) current->reset_dialog();
		}
	}
	inline void changed(unsigned physical)
	{
		std::lock_guard lock(mutex);
		if (!current) return;
		++generation;
		for (unsigned p = 1; p < ports; ++p)
			if (mapping[p] == physical + 1)
			{
				if (current->players[p].learned.count) checkpoint(stage::changed_device);
				physical_state[p] = {};
				current->forget(p);
			}
	}
	// A game may stop polling an absent PS3 pad entirely. Windows still
	// delivers both edges. Never keep the emulated pad connected here.
	inline void physical(unsigned slot, bool attached)
	{
		if (!slot || slot >= ports) return;
		std::lock_guard lock(mutex);
		if (!current) return;
		for (unsigned p = 1; p < ports; ++p)
		{
			if (mapping[p] != slot + 1) continue;
			auto& s = physical_state[p];
			if (s.known && s.attached == attached) return;
			++generation;
			s = {true, attached, false};
			checkpoint(attached ? stage::physical_on : stage::physical_off);
			current->status(p, attached);
			return;
		}
	}
	inline void reported(unsigned port, bool connected)
	{
		std::lock_guard lock(mutex);
		if (!current || !port || port >= ports || mapping[port] < 2 || mapping[port] > ports) return;
		checkpoint(connected ? stage::guest_on : stage::guest_off);
		auto& s = physical_state[port];
		if (s.known && (!s.attached || (!connected && !s.confirmed)))
		{
			if (s.attached != connected) checkpoint(stage::stale);
			return;
		}
		s.confirmed = connected;
		if (current->players[port].online != connected) ++generation;
		current->status(port, connected);
	}
	inline key poll(unsigned port, bool cross, bool circle, bool up, bool down, bool other)
	{
		std::lock_guard lock(mutex);
		return current ? current->input(port, cross, circle, up, down, other, now_ms()) : key::none;
	}
	inline bool frame(unsigned width, unsigned height, std::span<const std::uint8_t> bgra)
	{
		std::uint64_t epoch;
		{
			std::lock_guard lock(mutex);
			if (!current || !current->wanted()) return false;
			checkpoint(stage::scanning);
			epoch = generation;
		}
		const auto card = uwp_lbp_card::inspect(width, height, bgra);
		const auto standard = uwp_lbp_rows::detect(width, height, bgra);
		std::lock_guard lock(mutex);
		if (!current || epoch != generation || !current->wanted()) return false;
		if (card.reached >= uwp_lbp_card::step::span) checkpoint(stage::card_band);
		if (card.reached >= uwp_lbp_card::step::heading) checkpoint(stage::card_title);
		if (card.view.ready) checkpoint(stage::card_label);
		auto& d = current->screen;
		const auto owner = current->pending(0, true);
		const auto now = now_ms();
		// Keep one extractor for the whole route. Two methods can read the
		// same caption with slightly different antialiasing at its edges.
		const bool armed = owner && owner == current->pending(0, false) && !d.stopped;
		const bool pinned = armed || d.trail.count || d.manual || d.sent;
		const bool use_card = armed ? current->players[owner].learned.card :
			pinned ? d.card : card.view.ready || (!standard.ready && card.view.found);
		auto view = use_card ? card.view : standard;
		const bool visible = standard.geometry || standard.found || card.view.found;
		if (!view.found && visible && (pinned || standard.geometry)) view.found = true;
		// Keep the outgoing gameplay frame over the entrance fade. Exact
		// matches still require two complete reads by the learned method.
		const auto& other = use_card ? standard : card.view;
		if (armed && view.ready)
		{
			const auto& saved = current->players[owner].learned;
			if (!matches(view.heading, saved.title))
			{
				if (!d.issued && !d.moves && (!d.since || now < d.since + 200)) view.ready = false;
			}
			else if (saved.alternate.ready && other.ready && !matches(view.name, saved.rows[saved.count - 1]) &&
				matches(other.heading, saved.alternate.heading) && matches(other.name, saved.alternate.name))
			{
				// Keep the two-frame stability check even when the other
				// extractor is the one that recognizes the chosen print.
				view.name = saved.rows[saved.count - 1];
				record(seek::alternate_match);
			}
		}
		return current->observe(view, now, use_card, &other);
	}
}
