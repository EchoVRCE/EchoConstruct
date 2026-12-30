// CDN E5: binds Duplicate asset's planner (codecs::plan_duplicate) to the editor's stock index and the map's name,
// and applies the plan through the journal (persist::author_duplicate_asset).
#include <ui/duplicate_asset.hpp>

#include <chrono>
#include <filesystem>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include <echo/codecs/resource_refs.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/derived_marks.hpp>
#include <echo/platform/platform.hpp>
#include <ui/app_jobs.hpp>
#include <ui/controller.hpp>
#include <ui/material_api.hpp>

namespace echo::ui {
namespace {

Diagnostic blocking(std::string code, std::string message) { return {Severity::Blocking, std::move(code), std::move(message), {}, {}}; }

using IndexRead = std::shared_future<Result<dist::StockIndex>>;

// One stock index per corpus. Reading it lists every file of the game: seconds from a cold disk.
std::mutex            g_index_lock;
std::filesystem::path g_index_of;
IndexRead             g_index;

IndexRead stock_index_read(const std::filesystem::path& corpus) {
    const std::lock_guard hold(g_index_lock);
    if (!g_index.valid() || g_index_of != corpus) {
        g_index = app_async([root = corpus.parent_path()] { return dist::StockIndex::load(root, platform::Platform::Win10); }).share();
        g_index_of = corpus;
    }
    return g_index;
}

}  // namespace

bool stock_index_ready(const std::filesystem::path& corpus) {
    return corpus.empty() || stock_index_read(corpus).wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

Result<const dist::StockIndex*> stock_index_for(const std::filesystem::path& corpus) {
    if (corpus.empty()) {
        return Result<const dist::StockIndex*>(std::vector<Diagnostic>{
            blocking("DUP.NO_CORPUS", "Duplicate asset needs the game's files; set them up first (Settings > Game).")});
    }
    const IndexRead                 read = stock_index_read(corpus);
    const Result<dist::StockIndex>& index = read.get();
    if (!index.has_value()) {
        const std::lock_guard hold(g_index_lock);
        if (g_index_of == corpus) g_index = {};   // the next one who asks reads again
        return Result<const dist::StockIndex*>(std::vector<Diagnostic>(index.diagnostics().begin(), index.diagnostics().end()));
    }
    return Result<const dist::StockIndex*>(&index.value());
}

namespace {

Result<std::optional<model::DerivedMark>> stock_mark_in(const dist::StockIndex& index, model::ResourceKind kind, u64 name) {
    const std::optional<u64> type = codecs::record_type_of(kind);
    if (!type || !index.contains(*type, name)) return Result<std::optional<model::DerivedMark>>(std::optional<model::DerivedMark>{});
    const auto sha = index.sha256_of(*type, name);
    if (!sha.has_value()) {
        return Result<std::optional<model::DerivedMark>>(std::vector<Diagnostic>(sha.diagnostics().begin(), sha.diagnostics().end()));
    }
    model::DerivedMark mark;
    mark.stock_type   = *type;
    mark.stock_name   = name;
    mark.stock_sha256 = sha.value();
    return Result<std::optional<model::DerivedMark>>(std::optional<model::DerivedMark>(mark));
}

}  // namespace

Result<model::DuplicatePlan> duplicate_plan(const EditorController& c, model::ResourceKind kind, u64 name) {
    const Result<const dist::StockIndex*> stock = stock_index_for(c.session().corpus());
    if (!stock.has_value()) return Result<model::DuplicatePlan>(std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end()));
    const dist::StockIndex& index    = *stock.value();
    const std::string       map_name = c.session().export_map_name();

    codecs::DuplicateDeps deps;
    deps.stock_source = [&index](model::ResourceKind k, u64 n) { return stock_mark_in(index, k, n); };
    deps.map_owned_name = [&map_name](u64 n) -> Result<u64> {
        const Result<keys::MapScopedKey> alias = keys::override_alias(map_name, n);
        if (!alias.has_value()) return Result<u64>(std::vector<Diagnostic>(alias.diagnostics().begin(), alias.diagnostics().end()));
        return Result<u64>(static_cast<u64>(alias.value().hash));
    };
    deps.name_taken = [&index](model::ResourceKind k, u64 n) {
        const std::optional<u64> type = codecs::record_type_of(k);
        return type && index.contains(*type, n);
    };
    return codecs::plan_duplicate(c.document(), kind, name, deps);
}

namespace {

Result<ResourceId> run(EditorController& c, model::ResourceKind kind, u64 name) {
    // FWR-168: a converted material still under the game's key moves by the copy rule's one path, which re-points the
    // game's props to the copy too (or refuses with nothing changed).
    for (const model::Resource& r : c.document().resources) {
        if (kind != model::ResourceKind::Material || r.kind != kind || static_cast<u64>(r.name) != name) continue;
        if (!std::holds_alternative<model::MaterialBody>(r.body) || !own_copy_key(c, r.id)) break;
        const std::string label = "Duplicate asset";
        MaterialAction step(c, label);
        Result<ResourceId> copy = make_own_copy(c, r.id, label);
        if (copy.has_value()) step.commit();
        return copy;
    }
    Result<model::DuplicatePlan> plan = duplicate_plan(c, kind, name);
    if (!plan.has_value()) return Result<ResourceId>(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
    if (plan.value().reused) return Result<ResourceId>(*plan.value().reused);
    const model::RowRename first = plan.value().renames.front();
    Result<persist::AuthoredCommand> authored = persist::author_duplicate_asset(c.document(), plan.value(), "Duplicate asset");
    if (!authored.has_value()) return Result<ResourceId>(std::vector<Diagnostic>(authored.diagnostics().begin(), authored.diagnostics().end()));
    if (!c.session().apply(std::move(authored))) {
        return Result<ResourceId>(std::vector<Diagnostic>{blocking("DUP.NOT_APPLIED", "The duplicate was not made; see the messages.")});
    }
    for (const model::Resource& r : c.document().resources) {
        if (r.kind == first.mark.kind && r.name == first.name) return Result<ResourceId>(r.id);
    }
    return Result<ResourceId>(std::vector<Diagnostic>{blocking("DUP.NOT_APPLIED", "The duplicate is missing after the edit.")});
}

Status status_of(const Result<ResourceId>& r) {
    return r.has_value() ? Status{} : Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

}  // namespace

Result<ResourceId> duplicate_asset_by_key(EditorController& c, model::ResourceKind kind, u64 name) { return run(c, kind, name); }

Result<std::optional<model::DerivedMark>> stock_source_mark(const EditorController& c, model::ResourceKind kind, u64 name) {
    const Result<const dist::StockIndex*> stock = stock_index_for(c.session().corpus());
    if (!stock.has_value()) {
        return Result<std::optional<model::DerivedMark>>(std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end()));
    }
    return stock_mark_in(*stock.value(), kind, name);
}

Status duplicate_asset(EditorController& c, ResourceId id) {
    const model::Resource* res = model::find_resource(c.document(), id);
    if (res == nullptr) return Status({blocking("DUP.NOT_FOUND", "The asset is no longer in the map.")});
    return status_of(run(c, res->kind, static_cast<u64>(res->name)));
}

Status duplicate_asset_fix(EditorController& c, u64 record_type, u64 name) {
    for (const model::Resource& r : c.document().resources) {
        if (static_cast<u64>(r.name) == name && codecs::record_type_of(r.kind) == record_type) return duplicate_asset(c, r.id);
    }
    return Status({blocking("DUP.NOT_FOUND", "The map does not hold this asset as a texture or material, so Duplicate asset cannot copy it.")});
}

}  // namespace echo::ui
