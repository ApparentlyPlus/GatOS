#include <kernel/drivers/font.h>

static psf1_font_t g_current_font;

void font_init(void) {
    g_current_font.header = (psf1_header_t*)(uintptr_t)vga_font;
    g_current_font.glyph_buffer = (void*)(uintptr_t)(vga_font + sizeof(psf1_header_t));
}

psf1_font_t* font_get_current(void) {
    return &g_current_font;
}

// Unicode to CP437 Mapping Table
// Maps common UTF-8 codepoints back to the VGA font indices.
uint8_t unicode_to_cp437(uint32_t codepoint) {
    if (codepoint < 128) return (uint8_t)codepoint; // ASCII 1:1

    // Extended Characters Mapping
    switch (codepoint) {
        // Special Symbols
        case 0x263A: return 1;  // ☺
        case 0x263B: return 2;  // ☻
        case 0x2665: return 3;  // ♥
        case 0x2666: return 4;  // ♦
        case 0x2663: return 5;  // ♣
        case 0x2660: return 6;  // ♠
        case 0x2022: return 7;  // •
        case 0x25D8: return 8;  // ◘
        case 0x25CB: return 9;  // ○
        case 0x25D9: return 10; // ◙
        case 0x2642: return 11; // ♂
        case 0x2640: return 12; // ♀
        case 0x266A: return 13; // ♪
        case 0x266B: return 14; // ♫
        case 0x263C: return 15; // ☼
        case 0x25BA: return 16; // ►
        case 0x25C4: return 17; // ◄
        case 0x2195: return 18; // ↕
        case 0x203C: return 19; // ‼
        case 0x00B6: return 20; // ¶
        case 0x00A7: return 21; // §
        case 0x25AC: return 22; // ▬
        case 0x21A8: return 23; // ↨
        case 0x2191: return 24; // ↑
        case 0x2193: return 25; // ↓
        case 0x2192: return 26; // →
        case 0x2190: return 27; // ←
        case 0x221F: return 28; // ∟
        case 0x2194: return 29; // ↔
        case 0x25B2: return 30; // ▲
        case 0x25BC: return 31; // ▼

        // Latin Extended
        case 0x00C7: return 128; // Ç
        case 0x00FC: return 129; // ü
        case 0x00E9: return 130; // é
        case 0x00E2: return 131; // â
        case 0x00E4: return 132; // ä
        case 0x00E0: return 133; // à
        case 0x00E5: return 134; // å
        case 0x00E7: return 135; // ç
        case 0x00EA: return 136; // ê
        case 0x00EB: return 137; // ë
        case 0x00E8: return 138; // è
        case 0x00EF: return 139; // ï
        case 0x00EE: return 140; // î
        case 0x00EC: return 141; // ì
        case 0x00C4: return 142; // Ä
        case 0x00C5: return 143; // Å
        case 0x00C9: return 144; // É
        case 0x00E6: return 145; // æ
        case 0x00C6: return 146; // Æ
        case 0x00F4: return 147; // ô
        case 0x00F6: return 148; // ö
        case 0x00F2: return 149; // ò
        case 0x00FB: return 150; // û
        case 0x00F9: return 151; // ù
        case 0x00FF: return 152; // ÿ
        case 0x00D6: return 153; // Ö
        case 0x00DC: return 154; // Ü
        case 0x00A2: return 155; // ¢
        case 0x00A3: return 156; // £
        case 0x00A5: return 157; // ¥
        case 0x20A7: return 158; // ₧
        case 0x0192: return 159; // ƒ
        case 0x00E1: return 160; // á
        case 0x00ED: return 161; // í
        case 0x00F3: return 162; // ó
        case 0x00FA: return 163; // ú
        case 0x00F1: return 164; // ñ
        case 0x00D1: return 165; // Ñ
        case 0x00AA: return 166; // ª
        case 0x00BA: return 167; // º
        case 0x00BF: return 168; // ¿
        case 0x2310: return 169; // ⌐
        case 0x00AC: return 170; // ¬
        case 0x00BD: return 171; // ½
        case 0x00BC: return 172; // ¼
        case 0x00A1: return 173; // ¡
        case 0x00AB: return 174; // «
        case 0x00BB: return 175; // »

        // Box Drawing (Light/Heavy/Double)
        case 0x2591: return 176; // ░
        case 0x2592: return 177; // ▒
        case 0x2593: return 178; // ▓
        case 0x2502: return 179; // │
        case 0x2524: return 180; // ┤
        case 0x2561: return 181; // ╡
        case 0x2562: return 182; // ╢
        case 0x2556: return 183; // ╖
        case 0x2555: return 184; // ╕
        case 0x2563: return 185; // ╣
        case 0x2551: return 186; // ║
        case 0x2557: return 187; // ╗
        case 0x255D: return 188; // ╝
        case 0x255C: return 189; // ╜
        case 0x255B: return 190; // ╛
        case 0x2510: return 191; // ┐
        case 0x2514: return 192; // └
        case 0x2534: return 193; // ┴
        case 0x252C: return 194; // ┬
        case 0x251C: return 195; // ├
        case 0x2500: return 196; // ─
        case 0x253C: return 197; // ┼
        case 0x255E: return 198; // ╞
        case 0x255F: return 199; // ╟
        case 0x255A: return 200; // ╚
        case 0x2554: return 201; // ╔
        case 0x2569: return 202; // ╩
        case 0x2566: return 203; // ╦
        case 0x2560: return 204; // ╠
        case 0x2550: return 205; // ═
        case 0x256C: return 206; // ╬
        case 0x2567: return 207; // ╧
        case 0x2568: return 208; // ╨
        case 0x2564: return 209; // ╤
        case 0x2565: return 210; // ╥
        case 0x2559: return 211; // ╙
        case 0x2558: return 212; // ╘
        case 0x2552: return 213; // ╒
        case 0x2553: return 214; // ╓
        case 0x256B: return 215; // ╫
        case 0x256A: return 216; // ╪
        case 0x2518: return 217; // ┘
        case 0x250C: return 218; // ┌

        // Block Elements
        case 0x2588: return 219; // █
        case 0x2584: return 220; // ▄
        case 0x258C: return 221; // ▌
        case 0x2590: return 222; // ▐
        case 0x2580: return 223; // ▀

        // Math / Greek
        case 0x03B1: return 224; // α
        case 0x00DF: return 225; // ß
        case 0x0393: return 226; // Γ
        case 0x03C0: return 227; // π
        case 0x03A3: return 228; // Σ
        case 0x03C3: return 229; // σ
        case 0x00B5: return 230; // µ
        case 0x03C4: return 231; // τ
        case 0x03A6: return 232; // Φ
        case 0x0398: return 233; // Θ
        case 0x03A9: return 234; // Ω
        case 0x03B4: return 235; // δ
        case 0x221E: return 236; // ∞
        case 0x03C6: return 237; // φ
        case 0x03B5: return 238; // ε
        case 0x2229: return 239; // ∩
        case 0x2261: return 240; // ≡
        case 0x00B1: return 241; // ±
        case 0x2265: return 242; // ≥
        case 0x2264: return 243; // ≤
        case 0x2320: return 244; // ⌠
        case 0x2321: return 245; // ⌡
        case 0x00F7: return 246; // ÷
        case 0x2248: return 247; // ≈
        case 0x00B0: return 248; // °
        case 0x2219: return 249; // ∙
        case 0x00B7: return 250; // ·
        case 0x221A: return 251; // √
        case 0x207F: return 252; // ⁿ
        case 0x00B2: return 253; // ²
        case 0x25A0: return 254; // ■
        case 0x00A0: return 255; // NBSP

        default: return 0; // Not found
    }
}