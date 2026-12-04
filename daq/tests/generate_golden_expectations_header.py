#!/usr/bin/env python3
"""Generate C++ golden & T0 fixture expectations header from core/daq/tests/golden.yml."""

from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from generate_fsm_contract_header import fail, load_yaml  # noqa: E402


def _hex_status_list(hex_items: list[str]) -> str:
    if not hex_items:
        return "{}"
    entries = []
    for item in hex_items:
        s = str(item)
        if len(s) != 8:
            fail(f"status hex must be 8 hex chars, got {s}")
        b = [int(s[i : i + 2], 16) for i in range(0, 8, 2)]
        entries.append(f"{{0x{b[0]:02X}, 0x{b[1]:02X}, 0x{b[2]:02X}, 0x{b[3]:02X}}}")
    return "{{" + ", ".join(entries) + "}}"


def _adm_counts_array(active_adms: list[int], triggers_per_adm: int) -> str:
    counts = [0] * 8
    for adm in active_adms:
        counts[int(adm)] = int(triggers_per_adm)
    return "{{" + ", ".join(f"{c}ULL" for c in counts) + "}}"


def main() -> int:
    if len(sys.argv) != 3:
        fail("usage: generate_golden_expectations_header.py <golden.yml> <output_hh>")

    golden_path = pathlib.Path(sys.argv[1])
    out_path = pathlib.Path(sys.argv[2])

    data = load_yaml(golden_path)
    if not data:
        fail("empty golden.yml")

    fixtures = []
    t0_cuts = []
    for ref, entry in data.items():
        if "@" not in ref:
            fail(f"top-level key {ref} must be <id>@<version>")
        ds, ver = ref.split("@", 1)
        specs = entry["fixtures"] if isinstance(entry, dict) and "fixtures" in entry else [entry]
        for spec in specs:
            fixtures.append((ref, ds, ver, spec))
            if "t0_cut" in spec:
                t0_cuts.append((ref, spec, spec["t0_cut"]))

    lines: list[str] = [
        "// Generated from core/daq/tests/golden.yml. Do not edit.",
        "#pragma once",
        "",
        "#include <array>",
        "#include <cstddef>",
        "#include <cstdint>",
        "#include <string_view>",
        "",
        "namespace muon::daq::golden_test {",
        "",
        "struct ExpectedStreamSpec {",
        "  std::string_view fixture_id;",
        "  std::string_view dataset_ref;",
        "  std::string_view dataset_id;",
        "  std::string_view dataset_ver;",
        "  std::string_view relpath;",
        "  std::uint64_t total_bytes;",
        "  std::uint64_t usb_frames;",
        "  std::uint8_t mode_byte;",
        "  std::size_t chips_per_frame;",
        "  std::uint64_t status_frames;",
        "  std::array<std::array<std::uint8_t, 4>, 4> status_bytes;",
        "  std::uint16_t first_frame_index;",
        "  std::uint16_t last_frame_index;",
        "  std::uint64_t continuity_gaps;",
        "  std::uint64_t timestamp_wraps;",
        "  std::uint64_t crc_errors;",
        "  std::uint64_t sync_mismatches;",
        "  std::uint64_t chip_word_errors;",
        "  std::array<std::uint64_t, 8> adm_frame_counts;",
        "};",
        "",
        f"inline constexpr std::array<ExpectedStreamSpec, {len(fixtures)}> kGoldenFixtures = {{{{",
    ]

    for ref, ds, ver, spec in fixtures:
        st_hex = list(spec.get("status_frames_hex", []))
        if len(st_hex) > 4:
            fail("expected at most 4 status frames in golden fixture")
        padded_hex = st_hex + ["00000000"] * (4 - len(st_hex))
        lines.append(
            f'    {{"{spec["fixture_id"]}", "{ref}", "{ds}", "{ver}", "{spec["relpath"]}", '
            f'{int(spec["total_bytes"])}ULL, {int(spec["usb_frames"])}ULL, '
            f'0x{int(spec["mode_byte"]):02X}, {int(spec["chips_per_frame"])}U, '
            f'{int(spec["status_frames"])}ULL, {_hex_status_list(padded_hex)}, '
            f'{int(spec["first_frame_index"])}U, {int(spec["last_frame_index"])}U, '
            f'{int(spec["continuity_gaps"])}ULL, {int(spec["timestamp_wraps"])}ULL, '
            f'{int(spec["crc_errors"])}ULL, {int(spec["sync_mismatches"])}ULL, '
            f'{int(spec["chip_word_errors"])}ULL, '
            f'{_adm_counts_array(spec["active_adms"], spec["triggers_per_adm"])}}},'
        )

    lines += [
        "}};",
        "",
        f"inline constexpr std::array<ExpectedStreamSpec, {len(t0_cuts)}> kT0Fixtures = {{{{",
    ]

    for ref, spec, cut in t0_cuts:
        st_hex = list(cut.get("status_frames_hex", []))
        padded_hex = st_hex + ["00000000"] * (4 - len(st_hex))
        lines.append(
            f'    {{"{spec["fixture_id"]}_T0", "{ref}", "", "", "{cut["file"]}", '
            f'{int(cut["total_bytes"])}ULL, {int(cut["usb_frames"])}ULL, '
            f'0x{int(spec["mode_byte"]):02X}, {int(spec["chips_per_frame"])}U, '
            f'{int(cut["status_frames"])}ULL, {_hex_status_list(padded_hex)}, '
            f'{int(cut["first_frame_index"])}U, {int(cut["last_frame_index"])}U, '
            f'0ULL, {int(cut["timestamp_wraps"])}ULL, 0ULL, 0ULL, 0ULL, '
            f'{_adm_counts_array(spec["active_adms"], cut["triggers_per_adm"])}}},'
        )

    lines += [
        "}};",
        "",
        "}  // namespace muon::daq::golden_test",
        "",
    ]

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
