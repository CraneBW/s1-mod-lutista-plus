"""FSD1 is an ordinary copied S1KV blob, not an encoder receipt."""
import struct
import zlib

import pytest

from tools.read_film_shot import FIELDS, TAIL, OPTICS_TAIL, read_history, read_root


def slot(gen, result=None, tail=None, optics=None, extra=b""):
    if result is None:
        body = b""
        count = 0
    else:
        values = dict.fromkeys(FIELDS, 0) | {
            "sequence": 3, "result": result, "edge": 65, "width": 6000,
            "height": 4000, "pb1_overlay_swaps": 3, "total_ms": 600,
        }
        if tail is not None:
            values |= dict.fromkeys(TAIL, 0) | tail
        if optics is not None:
            values |= dict.fromkeys(OPTICS_TAIL, 0) | optics
        data = struct.pack(f"<4sI{len(values)}I", b"FSD1", 8 + 4*len(values) + len(extra), *values.values()) + extra
        body = b"\x08film_sim" + struct.pack("<BH", 0, 1) + b"\x0a_film_shot"
        body += struct.pack("<BH", 4, len(data)) + data
        count = 1
    header = struct.pack("<4sHHIII", b"S1KV", 1, count, gen, len(body), zlib.crc32(body))
    return header + struct.pack("<I", zlib.crc32(header)) + body


def test_select_latest_and_keep_observations_separate(tmp_path):
    (tmp_path/"S1_UD_A.BIN").write_bytes(slot(0xffffffff, 3))
    (tmp_path/"S1_UD_B.BIN").write_bytes(slot(0, 1))
    result = read_root(tmp_path)
    assert result["slot"] == "S1_UD_B.BIN" and result["generation"] == 0 and result["result"] == 1
    assert result["pb1_overlay_swaps"] == 3 and result["consumer_buffer_transitions"] == 0
    assert result["jpeg_saved_verified"] is False
    assert "delay_elapsed_ticks" not in result and "progress_drawn" not in result


def test_no_silent_diagnostic_fallback(tmp_path):
    (tmp_path/"S1_UD_A.BIN").write_bytes(slot(7, 3))
    b = tmp_path/"S1_UD_B.BIN"
    b.write_bytes(slot(8))
    with pytest.raises(ValueError, match="最新配置无诊断"):
        read_root(tmp_path)
    b.write_bytes(slot(8)[:-1])
    assert read_root(tmp_path)["result"] == 3


def test_extended_clock_and_surface(tmp_path):
    path = tmp_path/"S1_UD_A.BIN"
    tail = {"delay_calls": 4, "optics_delay_calls": 4, "optics_delay_elapsed_ticks": 52,
            "layout_flags": 67, "ui_commits": 9, "progress_sent": 0x300, "progress_drawn": 0x258}
    path.write_bytes(slot(10, 1, tail))
    result = read_root(tmp_path)
    assert (result["delay_elapsed_ticks"], result["outside_delay_elapsed_ticks"]) == (52, 548)
    assert result["progress_drawn"] != result["progress_sent"] and result["ui_commits"] == 9
    assert "ring_bytes" not in result
    path.write_bytes(slot(11, 1, tail | {"layout_flags": 3}))
    assert read_root(tmp_path)["progress_drawn"] is None
    path.write_bytes(slot(12, 1, tail | {"optics_delay_calls": 5}))
    with pytest.raises(ValueError, match="延时证据"):
        read_root(tmp_path)


def test_extended_optics_phase_and_disjoint_totals(tmp_path):
    path = tmp_path/"S1_UD_B.BIN"
    tail = {"optics_ms": 88, "delay_calls": 4, "optics_delay_calls": 4, "optics_delay_elapsed_ticks": 12}
    sub = {"ring_bytes": 216*1024, "optics_flags": 3, "optics_capture_calls": 8,
           "optics_capture_call_ticks": 15, "optics_filter_call_ticks": 15,
           "optics_compose_call_ticks": 31, "optics_other_call_ticks": 5,
           "optics_capture_delay_calls": 4, "optics_capture_delay_ticks": 12}
    path.write_bytes(slot(11, 1, tail, sub))
    result = read_root(tmp_path)
    assert result["optics_table_expanded"] and result["ring_bytes"] == 221184
    assert result["optics_unattributed_ticks"] == 10 and result["optics_other_call_ticks"] == 5
    for invalid in ({"optics_compose_call_ticks": 42}, {"optics_flags": 2}, {"optics_capture_delay_ticks": 13}):
        path.write_bytes(slot(12, 1, tail, sub | invalid))
        with pytest.raises(ValueError, match="光学分段"):
            read_root(tmp_path)


def test_two_saves_do_not_imply_two_shots(tmp_path):
    a, b = tmp_path/"S1_UD_A.BIN", tmp_path/"S1_UD_B.BIN"
    a.write_bytes(slot(0, 1))
    b.write_bytes(slot(0xffffffff, 1))
    result = read_history(tmp_path)
    first, last = result["snapshots"]
    assert first["generation"] == 0xffffffff and result["latest_generation"] == last["generation"] == 0
    assert last["shot"] == first["shot"]
    assert "progress" not in last["shot"]
    a.write_bytes(slot(0))
    assert read_history(tmp_path)["snapshots"][-1]["shot"] is None
    with pytest.raises(ValueError, match="最新配置无诊断"):
        read_root(tmp_path)
    b.write_bytes(slot(0, 1))
    with pytest.raises(ValueError, match="冲突"):
        read_history(tmp_path)
    a.write_bytes(slot(0x80000000, 1))
    with pytest.raises(ValueError, match="冲突"):
        read_root(tmp_path)
    a.write_bytes(b.read_bytes())
    assert len(read_history(tmp_path)["snapshots"]) == 1


def test_actual_f9_timing_and_progress_words(tmp_path):
    tail = {
        "start_tick": 330135, "total_ms": 62041, "prepare_ms": 27, "color_ms": 5745,
        "optics_ms": 33700, "grain_ms": 22569, "delay_calls": 1220,
        "prepare_delay_calls": 11, "color_delay_calls": 159, "optics_delay_calls": 550,
        "grain_delay_calls": 500, "prepare_delay_elapsed_ticks": 27, "color_delay_elapsed_ticks": 347,
        "optics_delay_elapsed_ticks": 1149, "grain_delay_elapsed_ticks": 1031, "layout_flags": 67,
        "worker_delay_elapsed_ticks": 162, "progress_sent": 868, "progress_drawn": 0,
        "refresh_requests": 561, "ui_commits": 561, "pb1_overlay_swaps": 1,
    }
    optics = {"ring_bytes": 262144, "optics_flags": 3,
              "optics_capture_call_ticks": 9352, "optics_filter_call_ticks": 1136,
              "optics_compose_call_ticks": 22059, "optics_capture_delay_ticks": 51,
              "optics_filter_delay_ticks": 50, "optics_compose_delay_ticks": 1048,
              "optics_capture_delay_calls": 25, "optics_filter_delay_calls": 25,
              "optics_compose_delay_calls": 500}
    path = tmp_path/"S1_UD_B.BIN"
    path.write_bytes(slot(118, 1, tail, optics))
    shot = read_root(tmp_path)
    assert shot["progress"]["sent"] == {"phase": "颗粒", "percent": 100}
    assert shot["progress"]["drawn"] == {"phase": None, "percent": None}
    assert shot["progress_sent"] == 868 and shot["display_progress_missing"] is True
    assert shot["breakdown_ticks"] == {
        "prepare": 0, "color": 5398, "grain": 21538, "capture": 9352, "filter": 1136,
        "compose": 22059, "other": 0, "wait": 2554, "remaining": 4,
    }
    assert sum(shot["breakdown_ticks"].values()) == shot["total_ms"]
    for invalid in ({"total_ms": 62030}, {"color_ms": 200}, {"progress_sent": 0x365},
                    {"progress_drawn": 0x400}):
        path.write_bytes(slot(118, 1, tail | invalid, optics))
        with pytest.raises(ValueError, match="FSD1"):
            read_root(tmp_path)


def test_observed_and_unobserved_progress(tmp_path):
    path = tmp_path/"S1_UD_A.BIN"
    tail = {"progress_sent": 0x300, "progress_drawn": 0x234, "layout_flags": 67}
    path.write_bytes(slot(10, 1, tail))
    shot = read_root(tmp_path)
    assert shot["progress"]["drawn"] == {"phase": "光学扩散", "percent": 52}
    assert shot["progress"]["sent"]["percent"] == 0
    assert shot["display_progress_missing"] is False
    path.write_bytes(slot(11, 1, tail | {"layout_flags": 3}))
    shot = read_root(tmp_path)
    assert shot["display_progress_missing"] is None and shot["progress"]["drawn"] is None


def test_history_ignores_nonregular_slot(tmp_path):
    a, b = tmp_path/"S1_UD_A.BIN", tmp_path/"S1_UD_B.BIN"
    b.write_bytes(slot(117, 1))
    a.symlink_to(b)
    result = read_history(tmp_path)
    assert a.name in result["rejected"]
    assert [s["slot"] for s in result["snapshots"]] == [b.name]


@pytest.mark.parametrize("origin", (3, 4, 5))
def test_f10_grid_identity_precedes_menu_and_card_state(tmp_path, origin):
    # Known MC892 S1L6 v2 color header suffix. A path is still only an
    # index: even a valid RAM grid is not proof of a verified card copy.
    key = bytes.fromhex("0264000000000001000164007c1500001b410000245df6f710636c0a")
    tail = {"layout_flags": 67}
    prefix = struct.pack("<III12B", 6016, 6016, 418, origin, 0, 0, 0, 2, 184, 170, 112, 2, 64, 100, 100)
    path = tmp_path/"S1_UD_A.BIN"
    path.write_bytes(slot(10, 1, tail, {}, prefix + key))
    r = read_root(tmp_path)
    assert r["grid"]["path"] == "LUT/CACHE65/0A6C6310.L65"
    assert r["grid"]["card_verified_at_install"] == (origin != 5)
    assert r["recipe"]["preset"] == 2 and r["recipe"]["roll"] == 1 and not r["recipe"]["lift"]
    assert r["optics"]["halation"] == 170 and r["grain"]["strength"] == 64
    assert r["uv_stride"] == 6016 and r["y_mod8"] == 0
    path.write_bytes(slot(11, 1, tail, {}, prefix + key[:-1] + b"x"))
    with pytest.raises(ValueError, match="缓存键"):
        read_root(tmp_path)
    path.write_bytes(slot(11, 1, tail, {}, prefix[:12] + b"z" + prefix[13:] + key))
    with pytest.raises(ValueError, match="参数无效"):
        read_root(tmp_path)
