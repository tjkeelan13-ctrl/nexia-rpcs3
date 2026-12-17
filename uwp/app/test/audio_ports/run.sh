#!/usr/bin/env bash
# Linux x86-64 host test. Run with no arguments to check the source tree.
# --baseline checks .48's lifecycle losses. --previous checks .49's late starts.
# Only the console services, guest storage and audio device are simulated.
set -euo pipefail

kit=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$kit/../../../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
cp "$kit"/{boundaries.cpp,device.h} .

flags=()
case "${1:-}" in
	"")
		ln -s "$repo"/{rpcs3,uwp,Utilities} .
		flags+=(-DTEST_PORT_HANDOFF)
		;;
	--baseline)
		baseline=5409ba8ec30fcea5960cb6aaee06bd8d227b3755
		git -C "$repo" archive "$baseline" uwp/app rpcs3 Utilities | tar xf -
		;;
	--previous)
		git -C "$repo" archive a79c81849c6f3deae402fb94fa27e1c4f223b11d uwp/app rpcs3 Utilities | tar xf -
		flags+=(-DTEST_PORT_HANDOFF -DTEST_PREVIOUS)
		;;
	*) echo "Usage: $0 [--baseline | --previous]" >&2; exit 2 ;;
esac

# Compile the production definitions against host doubles. The rest of
# the emulator depends on the Windows SDK and the guest kernel.
audio=rpcs3/Emu/Cell/Modules/cellAudio.cpp
h=${audio%.cpp}.h
device=rpcs3/Emu/Audio/XAudio2/XAudio2Backend.cpp
sed -n '/^template <AudioChannelCnt channels, AudioChannelCnt downmix>/,/^}/p' "$audio" > mix.inc
sed -En '/^void XAudio2Backend::(OnVoiceProcessingPassStart|Play|Pause|SuspendPlayback)\(/,/^}/p' "$device" > xaudio-pass.inc
sed -En '/^(u32|u64|void) audio_ringbuffer::(enqueue|backend_write_callback|enqueue_silence|get_enqueued_samples|get_enqueued_playtime|commit_data|play|suspend_playback|flush|update)\(/,/^}/p' "$audio" > pcm.inc
sed -n '/AUDIO_BLOCK_SIZE_2CH =/,/PORT_FRONT_ONLY_SETTLE_PERIODS =/p' "$h" > constants.inc
sed -En '/u32 (position|mark_position)\(/,/^\s*}/p' "$h" > position.inc
sed -En '
	/^void audio_port::tag\(/,/^}/p
	/^std::tuple.*cell_audio_thread::count_port_buffer_tags\(/,/^}/p
	/^(bool|void) cell_audio_thread::(reset_ports|prepare_lbp_port|current_port)\(/,/^}/p
	/^error_code cellAudio(PortStart|PortStop|GetPortTimestamp)\(/,/^}/p
' "$audio" > lifecycle.inc

# Exercise the real initialization and index publication. The test supplies
# the mappings and clock, and stops before guest kernel event dispatch.
sed -n '/port->num_channels *= .*num_channels/,/port->timestamp *= /p' "$audio" > open.inc
sed -n '/std::memset(port.addr.get_ptr(), 0, size)/,/^[[:space:]]*break;/p' "$audio" | sed '$d' > allocate.inc
if [[ "${1:-}" == --baseline ]]; then
	sed -n '/^void cell_audio_thread::advance(/,/indices\[port.server_index \* 2\] = port.cur_pos;/p' "$audio" > advance.inc
	printf '\n }\n' >> advance.inc
else
	sed -En '
		/^bool cell_audio_thread::consume_(empty_)?ports\(/,/^}/p
		/^void cell_audio_thread::advance\(/,/const bool moved = consumed \|\| consume_ports\(timestamp\);/p
	' "$audio" > advance.inc
fi
printf '\n ++m_counter; m_last_period_end = timestamp;\n}\n' >> advance.inc

for name in mix lifecycle advance allocate open pcm xaudio-pass position constants; do
	test -s "$name.inc" || { echo "Missing definition in $name.inc" >&2; exit 1; }
done
g++ -std=gnu++20 -mcx16 -I. -Irpcs3 -Iuwp/app -O1 -g -fno-pie -no-pie \
	-fsanitize=address,undefined -fno-omit-frame-pointer -pthread "${flags[@]}" \
	boundaries.cpp Utilities/simple_ringbuf.cpp -latomic -o check-ports
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 ./check-ports
