# Generate a GBK two-byte table from Windows 54936 plus WHATWG GB18030 four-byte ranges.
# Run on Windows so Android/Linux decode matches MultiByteToWideChar(GB18030) for GBK.

from __future__ import annotations

import ctypes
import pathlib

kernel32 = ctypes.windll.kernel32
MB_ERR_INVALID_CHARS = 8
CP_GB18030 = 54936

# https://encoding.spec.whatwg.org/index-gb18030-ranges.txt (2024-09-18)
WHATWG_FOUR_BYTE = [
    (0, 0x0080), (36, 0x00A5), (38, 0x00A9), (45, 0x00B2), (50, 0x00B8),
    (81, 0x00D8), (89, 0x00E2), (95, 0x00EB), (96, 0x00EE), (100, 0x00F4),
    (103, 0x00F8), (104, 0x00FB), (105, 0x00FD), (109, 0x0102), (126, 0x0114),
    (133, 0x011C), (148, 0x012C), (172, 0x0145), (175, 0x0149), (179, 0x014E),
    (208, 0x016C), (306, 0x01CF), (307, 0x01D1), (308, 0x01D3), (309, 0x01D5),
    (310, 0x01D7), (311, 0x01D9), (312, 0x01DB), (313, 0x01DD), (341, 0x01FA),
    (428, 0x0252), (443, 0x0262), (544, 0x02C8), (545, 0x02CC), (558, 0x02DA),
    (741, 0x03A2), (742, 0x03AA), (749, 0x03C2), (750, 0x03CA), (805, 0x0402),
    (819, 0x0450), (820, 0x0452), (7922, 0x2011), (7924, 0x2017), (7925, 0x201A),
    (7927, 0x201E), (7934, 0x2027), (7943, 0x2031), (7944, 0x2034), (7945, 0x2036),
    (7950, 0x203C), (8062, 0x20AD), (8148, 0x2104), (8149, 0x2106), (8152, 0x210A),
    (8164, 0x2117), (8174, 0x2122), (8236, 0x216C), (8240, 0x217A), (8262, 0x2194),
    (8264, 0x219A), (8374, 0x2209), (8380, 0x2210), (8381, 0x2212), (8384, 0x2216),
    (8388, 0x221B), (8390, 0x2221), (8392, 0x2224), (8393, 0x2226), (8394, 0x222C),
    (8396, 0x222F), (8401, 0x2238), (8406, 0x223E), (8416, 0x2249), (8419, 0x224D),
    (8424, 0x2253), (8437, 0x2262), (8439, 0x2268), (8445, 0x2270), (8482, 0x2296),
    (8485, 0x229A), (8496, 0x22A6), (8521, 0x22C0), (8603, 0x2313), (8936, 0x246A),
    (8946, 0x249C), (9046, 0x254C), (9050, 0x2574), (9063, 0x2590), (9066, 0x2596),
    (9076, 0x25A2), (9092, 0x25B4), (9100, 0x25BE), (9108, 0x25C8), (9111, 0x25CC),
    (9113, 0x25D0), (9131, 0x25E6), (9162, 0x2607), (9164, 0x260A), (9218, 0x2641),
    (9219, 0x2643), (11329, 0x2E82), (11331, 0x2E85), (11334, 0x2E89), (11336, 0x2E8D),
    (11346, 0x2E98), (11361, 0x2EA8), (11363, 0x2EAB), (11366, 0x2EAF), (11370, 0x2EB4),
    (11372, 0x2EB8), (11375, 0x2EBC), (11389, 0x2ECB), (11682, 0x2FFC), (11686, 0x3004),
    (11687, 0x3018), (11692, 0x301F), (11694, 0x302A), (11714, 0x303F), (11716, 0x3094),
    (11723, 0x309F), (11725, 0x30F7), (11730, 0x30FF), (11736, 0x312A), (11982, 0x322A),
    (11989, 0x3232), (12102, 0x32A4), (12336, 0x3390), (12348, 0x339F), (12350, 0x33A2),
    (12384, 0x33C5), (12393, 0x33CF), (12395, 0x33D3), (12397, 0x33D6), (12510, 0x3448),
    (12553, 0x3474), (12851, 0x359F), (12962, 0x360F), (12973, 0x361B), (13738, 0x3919),
    (13823, 0x396F), (13919, 0x39D1), (13933, 0x39E0), (14080, 0x3A74), (14298, 0x3B4F),
    (14585, 0x3C6F), (14698, 0x3CE1), (15583, 0x4057), (15847, 0x4160), (16318, 0x4338),
    (16434, 0x43AD), (16438, 0x43B2), (16481, 0x43DE), (16729, 0x44D7), (17102, 0x464D),
    (17122, 0x4662), (17315, 0x4724), (17320, 0x472A), (17402, 0x477D), (17418, 0x478E),
    (17859, 0x4948), (17909, 0x497B), (17911, 0x497E), (17915, 0x4984), (17916, 0x4987),
    (17936, 0x499C), (17939, 0x49A0), (17961, 0x49B8), (18664, 0x4C78), (18703, 0x4CA4),
    (18814, 0x4D1A), (18962, 0x4DAF), (19043, 0x9FA6), (33469, 0xE76C), (33470, 0xE7C8),
    (33471, 0xE7E7), (33484, 0xE815), (33485, 0xE819), (33490, 0xE81F), (33497, 0xE827),
    (33501, 0xE82D), (33505, 0xE833), (33513, 0xE83C), (33520, 0xE844), (33536, 0xE856),
    (33550, 0xE865), (37845, 0xF92D), (37921, 0xF97A), (37948, 0xF996), (38029, 0xF9E8),
    (38038, 0xF9F2), (38064, 0xFA10), (38065, 0xFA12), (38066, 0xFA15), (38069, 0xFA19),
    (38075, 0xFA22), (38076, 0xFA25), (38078, 0xFA2A), (39108, 0xFE32), (39109, 0xFE45),
    (39113, 0xFE53), (39114, 0xFE58), (39115, 0xFE67), (39116, 0xFE6C), (39265, 0xFF5F),
    (39394, 0xFFE6), (189000, 0x10000),
]


def decode_cp(data: bytes) -> str | None:
    wlen = kernel32.MultiByteToWideChar(CP_GB18030, MB_ERR_INVALID_CHARS, data, len(data), None, 0)
    if wlen <= 0:
        return None
    wide = ctypes.create_unicode_buffer(wlen)
    if kernel32.MultiByteToWideChar(CP_GB18030, MB_ERR_INVALID_CHARS, data, len(data), wide, wlen) <= 0:
        return None
    return wide.value


def trail_index(trail: int) -> int | None:
    if 0x40 <= trail <= 0x7E:
        return trail - 0x40
    if 0x80 <= trail <= 0xFE:
        return trail - 0x41
    return None


def two_byte_table() -> list[int]:
    table = [0] * (126 * 190)
    for lead in range(0x81, 0xFF):
        for trail in range(0x40, 0xFF):
            ti = trail_index(trail)
            if ti is None:
                continue
            text = decode_cp(bytes((lead, trail)))
            if not text or len(text) != 1:
                continue
            cp = ord(text)
            if 0 < cp <= 0xFFFF:
                table[(lead - 0x81) * 190 + ti] = cp
    return table


def emit(table: list[int], dest: pathlib.Path) -> None:
    lines = [
        "// Generated by tools/gen_gb18030_table.py. Two-byte map: Windows 54936.",
        "// Four-byte ranges: WHATWG index-gb18030-ranges.txt.",
        "#pragma once",
        "#include <cstdint>",
        "#include <string>",
        "#include <string_view>",
        "",
        "namespace dice::legacy2::gb18030 {",
        "",
        "inline constexpr uint16_t kTwoByte[126 * 190] = {",
    ]
    row: list[str] = []
    for i, value in enumerate(table):
        row.append(f"0x{value:04X}")
        if len(row) == 16 or i == len(table) - 1:
            lines.append("    " + ", ".join(row) + ("," if i != len(table) - 1 else ""))
            row = []
    lines += [
        "};",
        "",
        "struct Range { uint32_t pointer; uint32_t codepoint; };",
        "inline constexpr Range kFourByte[] = {",
    ]
    for ptr, cp in WHATWG_FOUR_BYTE:
        lines.append(f"    {{{ptr}u, 0x{cp:X}u}},")
    lines += [
        "};",
        "",
        "inline int trailIndex(unsigned trail) {",
        "    if (trail >= 0x40 && trail <= 0x7E) return static_cast<int>(trail - 0x40);",
        "    if (trail >= 0x80 && trail <= 0xFE) return static_cast<int>(trail - 0x41);",
        "    return -1;",
        "}",
        "",
        "inline void appendUtf8(std::string& out, uint32_t cp) {",
        "    if (cp < 0x80) out += static_cast<char>(cp);",
        "    else if (cp < 0x800) {",
        "        out += static_cast<char>(0xC0 | (cp >> 6));",
        "        out += static_cast<char>(0x80 | (cp & 0x3F));",
        "    } else if (cp < 0x10000) {",
        "        out += static_cast<char>(0xE0 | (cp >> 12));",
        "        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));",
        "        out += static_cast<char>(0x80 | (cp & 0x3F));",
        "    } else {",
        "        out += static_cast<char>(0xF0 | (cp >> 18));",
        "        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));",
        "        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));",
        "        out += static_cast<char>(0x80 | (cp & 0x3F));",
        "    }",
        "}",
        "",
        "inline uint32_t fourByteCode(uint32_t pointer) {",
        "    const Range* best = nullptr;",
        "    for (const auto& range : kFourByte) {",
        "        if (range.pointer > pointer) break;",
        "        best = &range;",
        "    }",
        "    if (!best) return 0;",
        "    return best->codepoint + (pointer - best->pointer);",
        "}",
        "",
        "inline bool decodeToUtf8(std::string_view in, std::string& out) {",
        "    out.clear();",
        "    out.reserve(in.size() * 3);",
        "    size_t i = 0;",
        "    while (i < in.size()) {",
        "        const unsigned b1 = static_cast<unsigned char>(in[i]);",
        "        if (b1 < 0x80) { out += static_cast<char>(b1); ++i; continue; }",
        "        if (i + 3 < in.size()) {",
        "            const unsigned b2 = static_cast<unsigned char>(in[i + 1]);",
        "            const unsigned b3 = static_cast<unsigned char>(in[i + 2]);",
        "            const unsigned b4 = static_cast<unsigned char>(in[i + 3]);",
        "            if (b1 >= 0x81 && b1 <= 0xFE && b2 >= 0x30 && b2 <= 0x39",
        "                && b3 >= 0x81 && b3 <= 0xFE && b4 >= 0x30 && b4 <= 0x39) {",
        "                const uint32_t ptr = (((b1 - 0x81u) * 10u + (b2 - 0x30u)) * 126u + (b3 - 0x81u)) * 10u + (b4 - 0x30u);",
        "                const uint32_t cp = fourByteCode(ptr);",
        "                if (!cp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;",
        "                appendUtf8(out, cp);",
        "                i += 4;",
        "                continue;",
        "            }",
        "        }",
        "        if (i + 1 >= in.size() || b1 < 0x81 || b1 > 0xFE) return false;",
        "        const unsigned b2 = static_cast<unsigned char>(in[i + 1]);",
        "        const int ti = trailIndex(b2);",
        "        if (ti < 0) return false;",
        "        const uint16_t cp = kTwoByte[(b1 - 0x81u) * 190u + static_cast<unsigned>(ti)];",
        "        if (!cp) return false;",
        "        appendUtf8(out, cp);",
        "        i += 2;",
        "    }",
        "    return true;",
        "}",
        "",
        "}  // namespace dice::legacy2::gb18030",
        "",
    ]
    dest.write_text("\n".join(lines), encoding="utf-8")


def main() -> None:
    root = pathlib.Path(__file__).resolve().parents[1]
    dest = root / "src" / "storage" / "gb18030_table.h"
    print("building two-byte table...")
    table = two_byte_table()
    print(f"two-byte mapped={sum(1 for v in table if v)}")
    emit(table, dest)
    print("wrote", dest, "bytes", dest.stat().st_size)


if __name__ == "__main__":
    main()
