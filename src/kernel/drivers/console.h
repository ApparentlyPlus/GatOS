/*
 * console.h - Framebuffer text mode printing console interface
 *
 * Author: u/ApparentlyPlus
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <arch/x86_64/multiboot2.h>
#include <kernel/sys/spinlock.h>

#define CONSOLE_COLOR_BLACK 0
#define CONSOLE_COLOR_BLUE 1
#define CONSOLE_COLOR_GREEN 2
#define CONSOLE_COLOR_CYAN 3
#define CONSOLE_COLOR_RED 4
#define CONSOLE_COLOR_MAGENTA 5
#define CONSOLE_COLOR_BROWN 6
#define CONSOLE_COLOR_LIGHT_GRAY 7
#define CONSOLE_COLOR_DARK_GRAY 8
#define CONSOLE_COLOR_LIGHT_BLUE 9
#define CONSOLE_COLOR_LIGHT_GREEN 10
#define CONSOLE_COLOR_LIGHT_CYAN 11
#define CONSOLE_COLOR_LIGHT_RED 12
#define CONSOLE_COLOR_PINK 13
#define CONSOLE_COLOR_YELLOW 14
#define CONSOLE_COLOR_WHITE 15

typedef struct {
    uint32_t codepoint;
    uint8_t fg;
    uint8_t bg;
} console_char_t;

typedef struct {
    size_t cx;
    size_t cy;
    uint8_t fg;
    uint8_t bg;

    // Cursor State (Static Block)
    bool on;

    // UTF8 State
    uint32_t u8cp;
    int u8n;
    uint8_t u8lead;

    // ANSI State (0 = text, 1 = after ESC, 2 = inside ESC[ ... )
    uint8_t ansi_st;
    uint16_t ansi_p[8];
    uint8_t ansi_n;
    bool ansi_priv; // ESC[? sequences

    // Backbuffer
    console_char_t* buffer;
    size_t width;
    size_t height;

    // Sticky header, rows [0, header_rows) are reserved and never scrolled
    size_t header_rows;

    spinlock_t lock;
    int reent;

    // Dirty tracking
    uint8_t* dirty;

    // When true, we skip draw_glyph
    bool defer_render;
} console_t;

// Global Hardware Management
void console_init(multiboot_parser_t* parser);

// Instance Management
bool con_init(console_t* con);
void con_destroy(console_t* con);
void con_putc(console_t* con, char character);
void con_write_batch(console_t* con, const char* buf, size_t count);
void con_set_color(console_t* con, uint8_t foreground, uint8_t background);
void con_clear(console_t* con, uint8_t background);
void con_refresh(console_t* con);

// Sticky header
void con_header_init(console_t* con, size_t rows);
void con_header_write(console_t* con, size_t row, const char* text, uint8_t fg, uint8_t bg);

// Cursor Control
void con_enable_cursor(console_t* con, bool enabled);

// Global Accessors
void console_print_char(char character);
void console_set_color(uint8_t foreground, uint8_t background);
void console_clear(uint8_t background);
void console_enable_cursor(bool enabled);
size_t console_get_width();
size_t console_get_height();

// Crash console api (lock free, scheduler free). Also the static no-alloc console for builds
// without a scheduler/TTY (GATA_CAP_THREADS, caps.h).
size_t con_crash_width(void);
void con_crash_clear(uint8_t bg);
void con_crash_shadow_init(void);
void con_crash_set_colors(uint8_t fg, uint8_t bg);
void con_crash_putc(char c);
void con_crash_puts(const char* s);
void con_crash_printf(const char* fmt, ...);

