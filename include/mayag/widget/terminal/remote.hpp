#pragma once
// mayag::widget terminal/remote — a terminal talking to another machine
//
//   remote_guard(c, id, box, props)      a production host: a red hairline round the
//                                        terminal and a PROD user@host tag in its corner
//   connection_lost(c, id, box, props)   the link dropped: a card at the bottom, the
//                                        scrollback still readable above it
//
// Interaction: Clicked on node_id(id + ".reconnect") / node_id(id + ".close").

#include "overlays.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace mayag::dsl {

struct RemoteGuardProps {
    std::string who;   ///< "deploy@prod-db"
};

/// Always in view, never in the way.
template <ControlContext C>
[[nodiscard]] inline std::vector<Node> remote_guard(const C& c, std::string_view id, const TermBox& b, const RemoteGuardProps& p) {
    const Theme& t = c.theme;
    const auto red = t.danger, paper = t.background, ink = t.text_primary;
    const float fs = t.type_at(b.font_size, Tier::small);
    std::vector<Node> out;
    out.push_back((box() | size(b.size.x - 2.0f, b.size.y - 2.0f) | border(1.0f, mix(paper, red, 0.55f)) | absolute(1.0f, 1.0f)).build());
    const float cw = detail::term_cell_width(c, fs, b.family);
    const float tw = (static_cast<float>(term_detail::cells(p.who)) + 7.0f) * cw + fs * 2.4f;
    out.push_back((hud_chip(c, {{p.who, mix(red, ink, 0.35f)}}, {.tag = "PROD", .tone = red, .size = fs})
                   | id_of(id) | absolute(b.size.x - b.right_inset - 6.0f - tw, 6.0f)).build());
    return out;
}

struct ConnectionLostProps {
    std::string alias;      ///< "prod-db"
    std::string command;    ///< "ssh prod-db"
    double      gone = 0.0; ///< seconds since it dropped
    bool        motion = true;
    /// Reconnecting by itself: seconds until the next try (< 0: not
    /// scheduled -- the card waits for enter), and which try that is.
    double      retry_in = -1.0;
    int         attempt = 0;
    /// The program runs on there regardless (a tab kept on that machine):
    /// what to say about it ("your 2 tabs are still running there"). The card
    /// then offers only to try now -- closing from here could not reach it.
    std::string kept;
    std::string why;        ///< kept: the link's last words ("Connection refused")
    bool        trying = false;   ///< kept: a try is under way now
};

template <ControlContext C>
[[nodiscard]] inline Node connection_lost(const C& c, std::string_view id, const TermBox& b, const ConnectionLostProps& p) {
    using term_detail::mono;
    const Theme& t = c.theme;
    // red when it needs you; amber while it is getting itself back (a kept
    // tab is never lost: amber, whatever the link)
    const bool kept = !p.kept.empty();
    const bool recovering = p.retry_in >= 0.0 || kept;
    const auto red = t.readable(recovering ? t.warning : t.danger), paper = t.background, ink = t.text_primary, dim = mix(ink, paper, 0.45f);
    const float fs = t.type_at(b.font_size, Tier::body);
    const std::string base{id};
    const auto btn = [&](const char* part, std::string label_, std::string key, bool primary) {
        const std::string nid = base + "." + part;
        const bool hov = c.hovered(node_id(nid));
        return (h(mono(std::move(label_), t.type_at(b.font_size, Tier::small), primary ? paper : ink) | semibold,
                  mono(std::move(key), t.type_at(b.font_size, Tier::fine), primary ? mix(paper, ink, 0.25f) : dim))
                | gap(6.0f) | align(Align::center) | pad(0, 9.0f) | height(std::round(fs * 1.9f))
                | bg(primary ? (hov ? mix(ink, paper, 0.1f) : ink) : (hov ? mix(paper, ink, 0.1f) : paper.fade(0.0f)))
                | border(1.0f, primary ? ink : mix(paper, ink, 0.3f)) | pointer_cursor | id_of(nid)).build();
    };
    const std::string when = p.gone < 60.0 ? "just now" : std::to_string(static_cast<int>(p.gone / 60.0)) + "m ago";
    const int secs = static_cast<int>(std::ceil(std::max(p.retry_in, 0.0)));
    std::string status = !recovering ? p.command + " exited 255 \u00B7 the connection dropped or was refused"
                       : kept && p.trying ? "reconnecting now\u2026"
                       : kept && p.retry_in < 0.0 ? std::string{"not reachable"}
                       : secs <= 0  ? "reconnecting now\u2026"
                                    : "reconnecting in " + std::to_string(secs) + "s" +
                                          (p.attempt > 0 ? " \u00B7 try " + std::to_string(p.attempt + 1) : std::string{});
    if (kept && !p.why.empty()) status += " \u00B7 " + p.why;
    const float w = std::min(620.0f, b.size.x - 32.0f);
    const float e = std::clamp(static_cast<float>(p.gone) * 5.0f, 0.0f, 1.0f);
    const float ease = p.motion ? 1.0f - (1.0f - e) * (1.0f - e) * (1.0f - e) : 1.0f;
    std::vector<Node> lines;
    lines.push_back((h(mono(recovering ? "\u21BB" : "\u2716", t.type_at(b.font_size, Tier::fine), red), mono("lost " + p.alias, fs, ink) | semibold,
                       mono(when, t.type_at(b.font_size, Tier::fine), dim))
                     | gap(8.0f) | align(Align::center)).build());
    lines.push_back((mono(status, t.type_at(b.font_size, Tier::fine), recovering ? mix(red, ink, 0.3f) : dim) | ellipsis).build());
    if (kept)   // the point of keeping it: nothing is lost
        lines.push_back((h(mono("\u25CF", t.type_at(b.font_size, Tier::fine), t.readable(t.success)),
                           mono(p.kept, t.type_at(b.font_size, Tier::fine), mix(ink, paper, 0.2f)) | ellipsis)
                         | gap(6.0f) | align(Align::center)).build());
    std::vector<Node> row;
    row.push_back((v(std::move(lines)) | gap(4.0f) | grow() | min_size(0, 0)).build());
    if (!kept) row.push_back(btn("close", "close", "esc", false));
    row.push_back(btn("reconnect", kept ? "try now" : recovering ? "now" : "reconnect", "\u23CE", true));
    return (h(std::move(row))
            | gap(10.0f) | align(Align::center) | pad(10.0f, 14.0f) | width(w)
            | bg(mix(paper, ink, 0.04f)) | border(1.0f, mix(paper, red, 0.55f))
            | shadow(28.0f, colors::black.fade(0.45f), {0.0f, 10.0f}) | role(a11y::Role::dialog) | label("connection lost")
            | opacity(ease) | translate(0.0f, (1.0f - ease) * 12.0f)
            | absolute((b.size.x - w) * 0.5f, b.size.y - std::round(fs * (kept ? 6.4f : 5.2f)) - 18.0f)).build();
}

struct TakenElsewhereProps {
    std::string alias;      ///< where the tab runs: "dev" ("": on this computer)
    double      since = 0.0;   ///< seconds since it was taken (the card's entrance)
    bool        motion = true;
    bool        free = false;  ///< that computer let go since (it slept, closed the tab's window): any key carries on here
    std::string where;         ///< where it is shown now, after "open ": "on laptop", "in a window there" ("": "on another computer")
    std::string all_key;       ///< the chord that lists every tab ("ctrl+shift+L"): said under the button ("": not said)
    bool        live = false;  ///< the pane follows the tab as it changes there: one line at the foot of it, the screen left to read
    std::string sized;         ///< live: the size the tab has there when this pane shows a part of it ("212×58"; "": all of it)
    bool        type_takes = false;   ///< typing here takes it back too (said, so a key is not a surprise)
};

/// A tab that runs on (here, or kept on another machine) and that another
/// window shows now: this pane is a still of it. The screen as it left stays
/// behind -- it is where the work was, and where it comes back to -- and a
/// card in its middle says where the tab is shown and takes it back.
/// Calm: nothing is wrong, nothing is lost. Clicked on node_id(id + ".take").
template <ControlContext C>
[[nodiscard]] inline Node taken_elsewhere(const C& c, std::string_view id, const TermBox& b, const TakenElsewhereProps& p) {
    using term_detail::mono;
    const Theme& t = c.theme;
    const auto tone = t.readable(t.accent), paper = t.background, ink = t.text_primary, dim = mix(ink, paper, 0.4f);
    const float fs = t.type_at(b.font_size, Tier::body);
    const std::string nid = std::string{id} + ".take";
    const bool hov = c.hovered(node_id(nid));
    Node take = (h(mono(p.free ? "carry on" : "take back", t.type_at(b.font_size, Tier::small), paper) | semibold,
                   mono("\u23CE", t.type_at(b.font_size, Tier::fine), mix(paper, ink, 0.25f)))
                 | gap(6.0f) | align(Align::center) | pad(0, 11.0f) | height(std::round(fs * 2.0f))
                 | bg(hov ? mix(ink, paper, 0.12f) : ink) | border(1.0f, ink) | pointer_cursor | id_of(nid)).build();
    std::vector<Node> lines;
    const std::string where = p.where.empty() ? std::string{"on another computer"} : p.where;
    const std::string runs = p.alias.empty() ? std::string{"here"} : "on " + p.alias;
    if (p.live && !p.free) {
        // live: the screen is the point. One line at its foot says whose it is and takes it back.
        std::vector<Node> bar;
        bar.push_back(mono("\u25CF", t.type_at(b.font_size, Tier::fine), t.readable(t.success)).build());
        bar.push_back((mono("live", t.type_at(b.font_size, Tier::small), ink) | semibold).build());
        bar.push_back((mono((p.alias.empty() ? std::string{} : p.alias + " \u00B7 ") + "open " + where + (p.sized.empty() ? std::string{} : " \u00B7 " + p.sized + " there") +
                                (p.type_takes ? " \u00B7 type to have it here" : ""),
                            t.type_at(b.font_size, Tier::small), dim) | ellipsis | min_size(0, 0) | grow()).build());
        bar.push_back(std::move(take));
        const float bw = std::min(620.0f, b.size.x - 24.0f);
        const float be = std::clamp(static_cast<float>(p.since) * 5.0f, 0.0f, 1.0f);
        std::vector<Node> foot;
        foot.push_back(spacer().build());
        foot.push_back((h(std::move(bar))
                        | gap(9.0f) | align(Align::center) | pad(7.0f, 8.0f, 7.0f, 14.0f) | width(bw)
                        | bg(mix(paper, ink, 0.06f)) | border(1.0f, mix(paper, tone, 0.55f))
                        | shadow(22.0f, colors::black.fade(0.45f), {0.0f, 8.0f}) | role(a11y::Role::dialog) | label("live, open " + where)
                        | opacity(p.motion ? be : 1.0f)).build());
        return (v(std::move(foot)) | align(Align::center) | pad(0.0f, 0.0f, 14.0f, 0.0f) | size(b.size.x, b.size.y) | absolute(0.0f, 0.0f)).build();
    }
    lines.push_back((h(mono("\u25EB", t.type_at(b.font_size, Tier::fine), tone),
                       mono(p.free ? std::string{"the other computer let go of this tab"}
                            : p.alias.empty() ? "this tab is open " + where : p.alias + " \u00B7 open " + where, fs, ink) | semibold | ellipsis | min_size(0, 0))
                     | gap(8.0f) | align(Align::center)).build());
    lines.push_back((h(mono("\u25CF", t.type_at(b.font_size, Tier::fine), t.readable(t.success)),
                       mono(p.free ? "any key carries on here, where it left off"
                                   : "still running " + runs + " \u00B7 nothing is lost",
                            t.type_at(b.font_size, Tier::fine), dim) | ellipsis | min_size(0, 0))
                     | gap(6.0f) | align(Align::center)).build());
    std::vector<Node> act;
    act.push_back(std::move(take));
    if (!p.all_key.empty() && !p.free)
        act.push_back((mono(p.all_key + "  every tab", t.type_at(b.font_size, Tier::fine), mix(ink, paper, 0.55f))).build());
    std::vector<Node> row;
    row.push_back((v(std::move(lines)) | gap(6.0f) | grow() | min_size(0, 0)).build());
    row.push_back((v(std::move(act)) | gap(5.0f) | align(Align::end)).build());
    const float w = std::min(560.0f, b.size.x - 32.0f);
    const float e = std::clamp(static_cast<float>(p.since) * 5.0f, 0.0f, 1.0f);
    const float ease = p.motion ? 1.0f - (1.0f - e) * (1.0f - e) * (1.0f - e) : 1.0f;
    std::vector<Node> card;
    card.push_back((h(std::move(row))
                    | gap(14.0f) | align(Align::center) | pad(12.0f, 16.0f) | width(w)
                    | bg(mix(paper, ink, 0.05f)) | border(1.0f, mix(paper, tone, 0.55f))
                    | shadow(32.0f, colors::black.fade(0.5f), {0.0f, 12.0f}) | role(a11y::Role::dialog) | label("open " + where)
                    | opacity(ease) | translate(0.0f, (1.0f - ease) * 12.0f)).build());
    // (the still behind is veiled by the terminal itself, TermViewOptions::veil:
    // a scrim from here would darken the paper and leave the text as bright)
    return (v(std::move(card)) | center | size(b.size.x, b.size.y) | absolute(0.0f, 0.0f)).build();
}

}  // namespace mayag::dsl
