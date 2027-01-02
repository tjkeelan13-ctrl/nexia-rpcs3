#!/usr/bin/env python3
"""Decode local Gameplay and tagged incident exports. Accept a CSV row, queued report or JSON list."""
import argparse
import json
from pathlib import Path
import sys


# Paired fields list the low 16 bits first. The other fields are full words.
LAYOUT = (
    "draw_frames over_16667", "over_18000 over_20000", "over_25000 over_33333",
    "over_50000 peak_skipped_draws", "draw_frame_us", "excess_16667_us",
    "slow_incomplete slow_audio", "slow_fence slow_setup", "slow_fifo_jump slow_semaphore",
    "slow_pipeline slow_spu", "slow_read slow_upload", "feedback_armed feedback_sent",
    "fence_us", "sent_fence_us", "sent_frame_us", "sent_slow worst_frame_geometry",
    "worst_frame_us", "setup_us", "texture_us", "vertex_ms draw_ms",
    "retention_cap prediction_cap", "scheduled postponed", "late_links adopted",
    "prior_route observed", "demand_completed driver_over_1s", "driver_ms",
    "queue_over_250ms queue_over_1s", "queue_ms",
    "fragment_refs",
    "checks_skipped", "uploads", "invalid", "direct", "sampler_reuse", "deferred", "null_binds",
    "prefetch_queued prefetch_used", "prefetch_ready prefetch_discarded prefetch_failed",
    "demand_wait_ms peak_wait_ms", "peak_background_ms peak_sync_ms",
)


UNIFORM = ("context_requests", "context_reuses", "texture_param_requests", "texture_param_reuses")
EXTRA = UNIFORM + ("second_batches second_over_18000", "sampled_frames colorful_frames",
                   "colorful_with_skips peak_colorful_tiles")


def unpack(row):
    """Restore base fields and decode optional measurements without mutating input."""
    base = list(row)
    if len(base) < 352:
        return base, None
    mark = base[351]
    measurements = {}
    if (mark & ~0x900) == 0x4e324001 or \
            (mark & ~0x2900) == 0x4e324002 or (mark & ~0x3b00) == 0x4e324003:
        if len(base) < 394:
            return base, None
        owners, detail = base[392:394]
        if any(type(v) is not int or v < 0 or v > 0xffffffff for v in (owners, detail)):
            raise ValueError("Invalid LBP profile measurements")
        ops = ("checked missing_directory created directory_error opened_read opened_write missing_file "
               "open_error big_read little_read big_write little_write synced_after_write big_rename "
               "little_rename transfer_error").split()
        roles = ("p2_configured other_nonhost alternate_sku unresolved_path staged_sync native_host "
                 "native_nonhost native_p2 native_cancel fallback_used fallback_cancel host_savedata "
                 "nonhost_savedata p2_savedata nonhost_load p2_load").split()
        for field, value, labels in (("host", owners, ops), ("nonhost", owners >> 16, ops),
                                     ("configured_p2", detail, ops), ("flags", detail >> 16, roles)):
            measurements["lbp_" + field] = [name for bit, name in enumerate(labels) if value & (1 << bit)]
        base[392:394] = [0, 0]
        base[351] &= ~0x4000
        mark = base[351]
    if (mark & ~0x900) == 0x4e322002 or (mark & ~0x1b00) == 0x4e322003:
        if len(base) < (392 if mark & 0x1000 else 390):
            return base, None
        source, view = base[388:390]
        if any(type(v) is not int or v < 0 or v > 0xffffffff for v in (source, view)):
            raise ValueError("Invalid LBP view measurements")
        percent = (view >> 24) & 127
        measurements.update(source_width=source & 4095, source_height=(source >> 12) & 4095,
                            peak_majority_width=(view & 4095) or None, peak_majority_height=((view >> 12) & 4095) or None,
                            smaller_frame_percent=percent if percent <= 100 else None,
                            majority_varied=bool(view >> 31))
        for bit, name in enumerate(("gamma_adjusted", "limited_rgb", "stereo", "auto_aa", "guest_msaa",
                                    "host_msaa", "guest_multi_host_single", "source_varied"), 24):
            measurements[name] = bool(source & (1 << bit))
        base[388:390] = [0, 0]
        base[351] &= ~0x2000
        mark = base[351]
    if (mark & ~0xb00) == 0x4e321003:
        if len(base) < 392:
            return base, None
        counts, info = base[390:392]
        if any(type(v) is not int or v < 0 or v > 0xffffffff for v in (counts, info)):
            raise ValueError("Invalid transition measurements")
        measurements.update(sem_armed=counts & 255, sem_selections=(counts >> 8) & 255,
                          sem_timeouts=(counts >> 16) & 255, sem_returns=counts >> 24,
                          sem_observations=(info >> 8) & 255, sem_other_post_observations=(info >> 16) & 255,
                          sem_selected_parked_observations=info >> 24)
        for bit, name in enumerate(("untimed", "timed", "fifo", "priority", "primary", "other_post",
                                    "selected_parked", "uncertain")):
            measurements["sem_" + name] = bool(info & (1 << bit))
        base[390:392] = [0, 0]
        base[351] &= ~0x1000
        mark = base[351]
    # LBP1 used the second and third optional words as padding before .41.
    if (mark & ~0x800) == 0x4e320101 and len(base) >= 439 and (base[438] or base[374]):
        lead, events = base[438], base[374]
        if any(type(v) is not int or not 0 <= v <= 0xffffffff for v in (lead, events)):
            raise ValueError("Invalid LBP1 polling measurements")
        measurements.update(poll_groups=lead >> 16, poll_lead_blocks=(lead & 65535) / 256 if lead >> 16 else None,
                            poll_wraps=events & 255, poll_learned=(events >> 8) & 255,
                            poll_probes=(events >> 16) & 255, poll_returns=events >> 24)
    if measurements and not mark & 0x800:
        return base, measurements
    if (mark & ~0x300) in range(0x4e320801, 0x4e320805):
        detail = dict(zip(UNIFORM, base[216:220]))
        detail.update(measurements)
        base[216:220] = [0] * 4
        base[351] &= ~0x800
        return base, detail
    if (mark & ~0x900) not in (0x4e320405, 0x4e320406):
        return base, None
    if any(type(v) is not int or v < 0 or v > 0xffffffff for v in base):
        raise ValueError("Invalid numeric Gameplay row")
    slots = [108 + i if i < 108 else 221 + i - 108 for i in range(128)
             if base[216 + i // 32] & (1 << (i % 32))]
    layout = LAYOUT + EXTRA if mark & 0x800 else LAYOUT
    if len(slots) != len(layout):
        raise ValueError("Invalid MK9 extension mask")
    detail = {}
    for col, names in zip(slots, layout):
        n = base[col]
        base[col] = 0
        keys = names.split()
        widths = {1: (32,), 2: (16, 16), 3: (16, 8, 8)}[len(keys)]
        for name, bits in zip(keys, widths):
            detail[name] = n & ((1 << bits) - 1)
            n >>= bits
    base[216:220] = [0] * 4
    base[351] &= ~0xc00
    return base, detail


def fifo_fault(sample):
    """Decode the optional .38 terminal record on the last incident sample."""
    if len(sample) != 66 or sample[50] != 0x46333801:
        return None
    bits = sample[51]
    if type(bits) is not int or not 0x80000000 <= bits <= 0xffffffff:
        return None
    kinds = ("unknown", "method", "header_mapping", "malformed_control", "first_argument",
             "later_argument", "nested_call", "unmatched_return")
    first, last, attempts = bits & 15, (bits >> 4) & 15, (bits >> 16) & 255
    if first not in range(1, 8) or last not in range(1, 8) or not attempts:
        return None
    return dict(title_code=sample[59], elapsed_ms=sample[0], fifo_terminal=True,
                first=kinds[first], last=kinds[last], attempts=attempts,
                seen=[kinds[i] for i in range(1, 8) if bits & (1 << (i + 7))],
                ordered=bool(bits & (1 << 24)), inside_packet=bool(bits & (1 << 25)),
                at_restore=bool(bits & (1 << 26)))


def level_work(sample):
    """Decode work from an eligible LBP2 watchdog checkpoint."""
    if len(sample) != 66 or sample[59] != 2 or any(type(n) is not int or not 0 <= n <= 0xffffffff for n in sample):
        return None
    if (sample[50] & ~15) != 0x574b2300:
        return None
    return dict(title_code=2, elapsed_ms=sample[0], spu_config=sample[50] & 15,
                spu_pending=sample[51] & 65535, spu_active=sample[51] >> 16,
                gfx_oldest_ms=sample[55], gfx_queued=sample[56] & 65535, gfx_active=sample[56] >> 16,
                gfx_longest_ms=sample[57], render_stage=sample[58] & 15,
                render_age_ms=(sample[58] >> 4) if sample[58] else None,
                memory_waiters=sample[60], readbacks=sample[62] & 65535, retries=sample[62] >> 16,
                gfx_deferred=sample[63], spu_stall_deferred=sample[64])


def rows(data):
    if isinstance(data, dict):
        for name in ("last_sample", "rows", "reports"):
            if name in data:
                yield from rows(data[name])
                break
    elif isinstance(data, list):
        if data and all(type(x) is int for x in data):
            yield data
        else:
            for item in data:
                yield from rows(item)
    elif isinstance(data, str):
        for line in data.splitlines():
            body = line.rsplit("|", 1)[-1].strip()
            fields = body.rsplit(";", 1)[-1].split(",")
            if len(fields) == 66 and all(s.isdecimal() and len(s) <= 10 for s in fields):
                sample = [int(s) for s in fields]
                if fifo_fault(sample) or level_work(sample):
                    yield sample
                continue
            if ";" in body or ("|" in line and not line.startswith("7|")):
                continue
            # A truncated database projection may end midway through the last number.
            if len(fields) < 352 or not all(s.isdecimal() for s in fields[:352]):
                continue
            if not fields[-1].isdecimal():
                fields.pop()
            if all(s.isdecimal() for s in fields):
                yield [int(s) for s in fields]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="*", type=Path, help="Reads stdin if omitted")
    parser.add_argument("--base", action="store_true", help="Write restored legacy CSV only")
    args = parser.parse_args()
    for path in args.files or [None]:
        raw = path.read_text(encoding="utf-8-sig") if path else sys.stdin.read()
        for row in rows(json.loads(raw) if raw.lstrip().startswith(("[", "{")) else raw):
            incident = fifo_fault(row) or level_work(row)
            if incident:
                if not args.base:
                    print(json.dumps(incident))
                continue
            base, decoded = unpack(row)
            if args.base:
                print(",".join(map(str, base)))
                continue
            if decoded is None and (len(base) < 352 or (base[351] & ~0x100) not in (0x4e320005, 0x4e320006)):
                continue
            result = dict(title_code=base[351] & 15, session=base[256], elapsed_ms=base[257], reason=base[29],
                          duration_ms=base[0], frames=base[1], skipped_draws=base[258],
                          incomplete_frames=base[259], peak_ready_us=base[264], detail=decoded)
            if base[0] and base[29] in (1, 2):
                result["window_fps"] = round(base[1] * 1000 / base[0], 2)
            if decoded and decoded.get("draw_frame_us"):
                result["draw_fps"] = round(decoded["draw_frames"] * 1e6 / decoded["draw_frame_us"], 2)
            print(json.dumps(result))


if __name__ == "__main__":
    main()
