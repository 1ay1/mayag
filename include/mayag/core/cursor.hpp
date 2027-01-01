#pragma once
// mayag/core/cursor.hpp — the pointer shapes a node can ask for.
//
// Core vocabulary: Style carries one (`| cursor(...)`) and every platform
// maps it to its own cursor. Kept here, below both, so neither has to
// include the other.

#include <optional>
#include <string_view>

namespace mayag {

/// Standard cursor shapes: the CSS set (what Wayland's cursor-shape protocol,
/// kitty's OSC 22 and browsers name). A platform without one shows its
/// nearest.
enum class CursorShape : int {
    arrow = 0, text = 1, pointer = 2, crosshair = 3,
    resize_h = 4, resize_v = 5, resize_nwse = 6, resize_nesw = 7,
    grab = 8, grabbing = 9, not_allowed = 10, wait = 11,
    help = 12, progress = 13, context_menu = 14, cell = 15, vertical_text = 16,
    alias = 17, copy = 18, move = 19, no_drop = 20, all_scroll = 21,
    zoom_in = 22, zoom_out = 23, col_resize = 24, row_resize = 25,
    resize_n = 26, resize_e = 27, resize_s = 28, resize_w = 29,
    resize_ne = 30, resize_nw = 31, resize_se = 32, resize_sw = 33,
    none = 34,   // no pointer at all: over a film that plays
};

/// A shape by name: CSS names (kitty's OSC 22 table) and the X11
/// cursor-font names xterm's OSC 22 used, as aliases. nullopt: unknown.
[[nodiscard]] constexpr std::optional<CursorShape> cursor_named(std::string_view n) noexcept {
    struct Name { std::string_view name; CursorShape shape; };
    constexpr Name names[] = {
        {"none", CursorShape::none},
        {"default", CursorShape::arrow},        {"left_ptr", CursorShape::arrow},       {"arrow", CursorShape::arrow},
        {"top_left_arrow", CursorShape::arrow},
        {"text", CursorShape::text},            {"xterm", CursorShape::text},           {"ibeam", CursorShape::text},
        {"pointer", CursorShape::pointer},      {"hand", CursorShape::pointer},         {"hand2", CursorShape::pointer},
        {"pointing_hand", CursorShape::pointer},
        {"crosshair", CursorShape::crosshair},  {"tcross", CursorShape::crosshair},     {"cross", CursorShape::crosshair},
        {"ew-resize", CursorShape::resize_h},   {"sb_h_double_arrow", CursorShape::resize_h},
        {"ns-resize", CursorShape::resize_v},   {"sb_v_double_arrow", CursorShape::resize_v},
        {"nwse-resize", CursorShape::resize_nwse}, {"nesw-resize", CursorShape::resize_nesw},
        {"grab", CursorShape::grab},            {"openhand", CursorShape::grab},        {"hand1", CursorShape::grab},
        {"grabbing", CursorShape::grabbing},    {"closedhand", CursorShape::grabbing},  {"fleur", CursorShape::move},
        {"not-allowed", CursorShape::not_allowed}, {"forbidden", CursorShape::not_allowed}, {"crossed_circle", CursorShape::not_allowed},
        {"wait", CursorShape::wait},            {"watch", CursorShape::wait},           {"clock", CursorShape::wait},
        {"help", CursorShape::help},            {"question_arrow", CursorShape::help},
        {"progress", CursorShape::progress},    {"left_ptr_watch", CursorShape::progress},
        {"context-menu", CursorShape::context_menu},
        {"cell", CursorShape::cell},            {"plus", CursorShape::cell},
        {"vertical-text", CursorShape::vertical_text},
        {"alias", CursorShape::alias},          {"dnd-link", CursorShape::alias},
        {"copy", CursorShape::copy},            {"dnd-copy", CursorShape::copy},
        {"move", CursorShape::move},            {"dnd-move", CursorShape::move},
        {"no-drop", CursorShape::no_drop},      {"dnd-no-drop", CursorShape::no_drop},
        {"all-scroll", CursorShape::all_scroll},
        {"zoom-in", CursorShape::zoom_in},      {"zoom-out", CursorShape::zoom_out},
        {"col-resize", CursorShape::col_resize}, {"row-resize", CursorShape::row_resize},
        {"n-resize", CursorShape::resize_n},    {"top_side", CursorShape::resize_n},
        {"e-resize", CursorShape::resize_e},    {"right_side", CursorShape::resize_e},
        {"s-resize", CursorShape::resize_s},    {"bottom_side", CursorShape::resize_s},
        {"w-resize", CursorShape::resize_w},    {"left_side", CursorShape::resize_w},
        {"ne-resize", CursorShape::resize_ne},  {"top_right_corner", CursorShape::resize_ne},
        {"nw-resize", CursorShape::resize_nw},  {"top_left_corner", CursorShape::resize_nw},
        {"se-resize", CursorShape::resize_se},  {"bottom_right_corner", CursorShape::resize_se},
        {"sw-resize", CursorShape::resize_sw},  {"bottom_left_corner", CursorShape::resize_sw},
    };
    for (const auto& e : names)
        if (e.name == n) return e.shape;
    return std::nullopt;
}

}  // namespace mayag
