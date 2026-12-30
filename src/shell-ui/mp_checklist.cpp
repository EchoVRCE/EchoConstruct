#include <ui/mp_checklist.hpp>

#include <ui/finding_text.hpp>

#include <cctype>
#include <ostream>
#include <string>

namespace echo::ui::net {

namespace {

namespace md = model::mode;

detail::SheetMutant g_mutant = detail::SheetMutant::None;

std::string_view arg(const md::ModePart& p, std::string_view name) {
    for (const md::PartArg& a : p.args) {
        if (a.name != name) continue;
        if (const auto text = a.literal.text_form()) return *text;
        return {};
    }
    return {};
}

std::string spaced(std::string_view key) {
    std::string out(key);
    for (char& c : out) {
        if (c == '_') c = ' ';
    }
    return out;
}

std::string team_name(const md::ModePart& p) {
    const std::string_view team = arg(p, "team");
    return team.empty() ? std::string("its team") : std::string(team);
}

std::string part_label(const md::ModePart& p) { return "part " + std::to_string(p.id) + ", " + spaced(p.pattern); }

void check_row(std::string& out, std::string_view what, std::string_view check, std::string_view diverging) {
    out.append("[ ] ").append(what).append(": ").append(check).append("\n    Diverging looks like: ").append(diverging).append("\n");
}

void part_row(std::string& out, const md::ModePart& p) {
    const std::string label = " (" + part_label(p) + ")";
    const std::string_view key = p.pattern;
    if (key == "score_text") {
        const std::string team = team_name(p);
        check_row(out, "Score, " + team + label,
                  "A and B show the same " + team + " score within a second of each point, and B shows it again after a late join",
                  "A shows 3 while B shows 0 or an older number");
    } else if (key == "score_on_event") {
        const std::string_view event = arg(p, "event");
        check_row(out, "Scoring, " + team_name(p) + label,
                  "make " + (event.empty() ? std::string("its event") : std::string(event)) +
                      " happen once, from B: the score goes up by exactly one, on A and on B",
                  "the score goes up twice, or only on the headset that caused it");
    } else if (key == "clock_text") {
        check_row(out, "Clock" + label, "A and B show the same time within a second, also after a late join; at round end it reads 0:00 on both",
                  "B's clock stops, starts over when B joins, or runs ahead of A's");
    } else if (key == "round_timer_end") {
        const std::string_view seconds = arg(p, "seconds");
        check_row(out, "Round end after " + (seconds.empty() ? std::string("its time") : std::string(seconds) + " seconds") + label,
                  "the round ends once, at the same moment on A and B", "the round ends on one headset only, or twice");
    } else if (key == "team_wins_at_n") {
        const std::string_view points = arg(p, "points");
        check_row(out, "Round end when " + team_name(p) + " reaches " + (points.empty() ? std::string("its target") : std::string(points)) + label,
                  "the round ends once on A and B, and both show the same winner", "different winners, or the round goes on for one headset");
    } else if (key == "button_show_screen" || key == "button_message") {
        check_row(out, "Button" + label,
                  "Client B presses the button: only B's screen changes and A's stays as it was; then A presses it and only A's changes",
                  "both screens change, or B's press changes nothing");
    } else {
        check_row(out, "Part" + label, "A and B see the same result when it runs", "one headset shows it and the other does not");
    }
}

std::string_view diverging_for(std::string_view code) {
    if (code == "NET.GRAPH.UNSYNCED_READ") return "A shows the new value and B keeps the old one (3 on A, 0 on B)";
    if (code == "NET.GRAPH.DISPLAY_HOST_ONLY") return "the screen changes on A only; B's stays as it was";
    if (code == "NET.GRAPH.MOVE_EVERY_MACHINE") return "the object jumps, jitters or sits in different places on A and B";
    if (code == "NET.GRAPH.PRESS_HOST_ONLY") return "B's press does nothing on A; only A's press counts";
    if (code == "NET.GRAPH.MOVE_HOST_ONLY") return "the object moves on A only; on B it stays where it was";
    if (code == "NET.GRAPH.SHOW_HOST_ONLY") return "the light, effect or sound changes on A only";
    if (code == "NET.GRAPH.FRIENDLY_FIRE_HOST_ONLY") return "A's shots hurt teammates by the new rule and B's by the old one";
    if (code == "NET.GRAPH.EVENT_HOST_ONLY") return "what the event starts happens on A only";
    if (code == "NET.GRAPH.CLIENT_WRITE") return "the value changes when A sets it off, and stays the same when B does";
    if (code == "NET.GRAPH.RANDOM_EVERYWHERE") return "the random part happens at a different time on A and B";
    if (code == "NET.GRAPH.NO_RECEIVER") return "what the event starts doesn't happen on B";
    if (code == "NET.GRAPH.LATE_JOIN") return "B joins after the change and sees the object as it was at the start";
    if (code == "MODE.NET.UNGATED") return "a request arrives once per headset: a point counts twice or the round ends twice";
    return "A and B disagree about what this changes";
}

}  // namespace

namespace detail {
void set_sheet_mutant(SheetMutant m) noexcept { g_mutant = m; }
}  // namespace detail

bool is_net_finding(std::string_view code) noexcept { return code.starts_with("NET.") || code.starts_with("MODE.NET."); }

void mp_checklist(std::ostream& sheet, const md::ModeSpec& spec, std::span<const ThreadSplit> threads, std::span<const NetFinding> findings,
                  const std::optional<foundation::HexKey>& package_digest, std::string_view map_name) {
    std::string out;
    out.append("Two-player test sheet: ").append(map_name).append("\n");
    const std::string gametype = spec.gametypes.empty() ? std::string() : spec.gametypes.front();
    out.append("Mode: ").append(spec.name.empty() ? std::string(md::kind_label(spec.kind)) : spec.name).append(" (").append(spec.family).append(")");
    if (!gametype.empty()) out.append(", gametype ").append(gametype);
    out.append("\n\n");

    if (!package_digest) {
        out.append("Package: export first. Export the map, then save this sheet again so it names the package both headsets must run.\n"
                   "The checks below still apply.\n\n");
    } else {
        sheet << out << "Package: " << *package_digest;
        out.assign(" (this session's last export). Install that same export on both headsets;\n"
                   "save the sheet again after any new export.\n\n");
    }

    out.append("Setup\n");
    out.append("1. Machine A hosts and machine B joins. Both run the package above.\n");
    out.append("2. A starts a private match of ").append(map_name);
    if (!gametype.empty()) out.append(" with gametype ").append(gametype);
    out.append(". B joins A's match.\n");
    out.append("3. Late join: once a round is under way, B leaves and joins again, then repeats the rows that mention a late join.\n\n");

    out.append("Checks (look at both headsets for each row)\n");
    if (!spec.template_key.empty()) {
        check_row(out, "Round end (" + spaced(spec.template_key) + ")",
                  "the round ends once, at the same moment on A and B, with the same winner; only the host sends the end",
                  "the round ends on one headset only, twice, or with different winners");
    }
    for (const md::ModePart& p : spec.parts) part_row(out, p);
    for (const ThreadSplit& t : threads) {
        if (!t.press_entry) continue;
        check_row(out, "Press (" + t.entry_title + ")",
                  "B presses it and A watches: note whether A reacts (score, round, screen). Only the host's press is known to count "
                  "until this row passes",
                  "B's press does nothing on A, or counts twice");
    }
    if (spec.template_key.empty() && spec.parts.empty() && threads.empty()) out.append("The mode has no parts or graphs to check yet.\n");
    out.append("\n");

    out.append("Only the host sends\n");
    bool any_host_send = false;
    for (const ThreadSplit& t : threads) {
        if (!(t.host_effects & kAuthority)) continue;
        any_host_send = true;
        out.append("- ").append(t.entry_title).append(": when B causes it, the result must still reach A and B, once.\n");
    }
    if (!any_host_send) out.append("- Nothing: no graph sends a request behind the server check.\n");
    out.append("\n");

    if (!threads.empty()) {
        out.append("Who runs where\n");
        for (const ThreadSplit& t : threads) {
            out.append("- Starts at ").append(t.entry_title).append(". Host only: ").append(effect_names(t.host_effects));
            out.append(". Every headset: ").append(effect_names(t.every_effects)).append(".\n");
            if (t.every_effects & kAuthority) {
                out.append("  Warning: every headset sends its requests here, so B can score or end the round on its own: expect doubles.\n");
            }
            if (t.host_effects & kScreen) out.append("  Only A's screen changes here; B will not see it.\n");
            if (t.every_effects & kMove) out.append("  Every headset moves objects here: a networked object may jitter on B.\n");
        }
        out.append("\n");
    }

    out.append("Known risks (from the mode's checks)\n");
    std::size_t risks = 0;
    if (g_mutant != detail::SheetMutant::DropFindings) {
        for (const NetFinding& f : findings) {
            if (!is_net_finding(f.code)) continue;
            ++risks;
            const FindingText wording = finding_text(f.code);
            out.append("[ ] ").append(wording.title.empty() ? std::string_view(f.message) : wording.title);
            if (!f.graph.empty()) out.append(" (graph ").append(f.graph).append(")");
            out.append("\n    Diverging looks like: ").append(diverging_for(f.code)).append("\n");
        }
    }
    if (risks == 0) out.append("- None found by the checks.\n");
    sheet << out;
}

}  // namespace echo::ui::net
