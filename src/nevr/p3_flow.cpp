#include <echo/nevr/nevr_flow.hpp>

#include <charconv>

namespace echo::nevr {

int compare_versions(std::string_view a, std::string_view b) {
    if (a.starts_with('v')) a.remove_prefix(1);
    if (b.starts_with('v')) b.remove_prefix(1);
    while (!a.empty() || !b.empty()) {
        const auto take = [](std::string_view& text) {
            unsigned long long value = 0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            text.remove_prefix(static_cast<std::size_t>(end - text.data()));
            const std::size_t dot = text.find('.');
            text.remove_prefix(dot == std::string_view::npos ? text.size() : dot + 1);
            return error == std::errc{} ? value : 0ull;
        };
        const unsigned long long x = take(a), y = take(b);
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

NextStep next_step(const NevrInstallState& state, const LatestCheck& latest, const CompatVerdict* compat) {
    NextStep    step;
    const bool  verified = latest.state == LatestCheck::State::Verified && !latest.stable.empty();
    const std::string installed = !state.runtime.product_version.empty() ? state.runtime.product_version : state.record.release;
    step.version = verified ? latest.stable : installed;

    if (verified && latest.github_digest_agrees == false) {
        step.kind = NextStep::Kind::SourcesDisagree;
        step.status = "nevr: sources disagree, nothing offered";
        return step;
    }
    if (state.status == NevrStatus::Absent) {
        if (!verified) {
            step.kind = NextStep::Kind::Offline;
            step.status = "nevr not installed (offline: installing needs the internet once)";
            return step;
        }
        step.kind = NextStep::Kind::Install;
        step.action = InstallAction::Install;
        step.status = "Install nevr";
    } else if (state.status == NevrStatus::Broken) {
        step.kind = NextStep::Kind::Repair;
        step.action = InstallAction::Repair;
        if (!state.record.release.empty()) step.version = state.record.release;
        step.status = verified || !state.record.release.empty() ? "nevr needs repair" : "nevr needs repair (offline)";
        if (!verified && state.record.release.empty()) step.action.reset();
    } else if (!verified) {
        step.kind = NextStep::Kind::Offline;
        step.status = "nevr: offline, keeping v" + installed;
    } else if (compare_versions(installed, latest.stable) < 0 || compare_versions(state.record.release, latest.stable) < 0) {
        const bool self_update = state.config.update_enabled.value_or(true) && !state.config.pause_block;
        // The self-updater advances nevr-runtime.dll only; a host behind stable needs the installer.
        const bool host_behind = compare_versions(state.record.release, latest.stable) < 0;
        step.action = InstallAction::Update;
        if (self_update && !host_behind) {
            step.kind = NextStep::Kind::SelfUpdateComing;
            step.primary = false;
            step.status = "nevr: v" + latest.stable + " coming (self-update)";
        } else {
            step.kind = NextStep::Kind::Update;
            step.status = "Update available: nevr v" + latest.stable;
        }
    } else {
        step.kind = compare_versions(installed, latest.stable) > 0 ? NextStep::Kind::AheadOfStable : NextStep::Kind::UpToDate;
        step.version = installed;
        step.status = "nevr " + installed + (step.kind == NextStep::Kind::AheadOfStable ? ", ahead of stable" : ", up to date");
    }

    if (state.status == NevrStatus::Installed && !step.action &&
        (!state.plugin.present || !state.plugin_current || state.config.plugin_block != ConfigBlockState::Current ||
         state.legacy.content_root_present)) {
        step.kind = NextStep::Kind::PluginOnly;
        step.action = InstallAction::PluginOnly;
        step.status = "nevr " + installed + ": add EchoConstruct's map loader";
        if (state.plugin.present && state.plugin_current && state.config.plugin_block == ConfigBlockState::Current) {
            step.status = "nevr " + installed + ": move EchoConstruct's maps out of nevr's content folder";
        }
    }
    if (step.action && *step.action != InstallAction::PluginOnly && compat &&
        (compat->verdict == Compat::NewerApiHeldBack || compat->verdict == Compat::UnknownHeldBack)) {
        step.kind = NextStep::Kind::Held;
        step.status = "nevr: update held (plugin API " + (compat->target_api ? std::to_string(*compat->target_api) : std::string("unknown")) + ")";
    }
    if (state.hold.active && step.kind != NextStep::Kind::Held) {
        step.status += "; nevr updates paused by EchoConstruct";
    } else if (!state.hold.active && state.config.pause_block) {
        step.status += "; nevr updates paused by EchoConstruct (reason unknown)";
    }
    return step;
}

std::string_view plan_kind_name(PlanKind kind) {
    switch (kind) {
    case PlanKind::Download: return "download";
    case PlanKind::Backup: return "backup";
    case PlanKind::Copy: return "copy";
    case PlanKind::Move: return "move";
    case PlanKind::Delete: return "delete";
    case PlanKind::ConfigEdit: return "config";
    case PlanKind::RunInstaller: return "run";
    case PlanKind::Note: return "note";
    }
    return "note";
}

std::string_view action_name(InstallAction action) {
    switch (action) {
    case InstallAction::Install: return "Install";
    case InstallAction::Update: return "Update";
    case InstallAction::Repair: return "Repair";
    case InstallAction::PluginOnly: return "Add the map loader";
    }
    return "Install";
}

}  // namespace echo::nevr
