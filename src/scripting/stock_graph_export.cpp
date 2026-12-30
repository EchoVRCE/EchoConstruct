// X1c: the project's stored structural edits (Document::stock_graph_edits) reach the map export.
#include <echo/scripting/stock_edits.hpp>

#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/stock_lift.hpp>
#include <echo/scripting/view_graph.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace echo::script {
namespace {

std::vector<Diagnostic> copied(std::span<const Diagnostic> d) { return {d.begin(), d.end()}; }

Diagnostic no_script(u64 asset) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = "SCR.EDIT.NO_SCRIPT";
    d.subject = hex64(asset);
    d.message = "the project edits script " + hex64(asset) +
                ", whose StreamingScriptWin10 container the game files do not hold; the exit table is lifted "
                "through that container's PDB";
    return d;
}

Result<std::optional<std::vector<u8>>> stock_container(const std::filesystem::path& corpus, u64 asset) {
    const std::filesystem::path path = data_file(corpus, "StreamingScriptWin10", {}, asset);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return std::optional<std::vector<u8>>{};
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) return copied(bytes.diagnostics());
    return std::optional<std::vector<u8>>(std::move(bytes.value()));
}

// The stock container with its DLL replaced by `dll`, a copy the export already patched in place. Re-keying
// and constant edits rewrite bytes without moving any, so the stock PDB still describes the copy. A container
// too short to splice is returned unchanged for ScriptModule::open to refuse by name.
std::vector<u8> with_dll(std::vector<u8> container, std::span<const u8> dll) {
    if (container.size() < 24) return container;
    u32 stock_size = 0;
    std::memcpy(&stock_size, container.data() + 16, sizeof stock_size);
    const std::size_t pdb_at = 20 + std::size_t{stock_size};
    if (pdb_at > container.size()) return container;
    std::vector<u8> out;
    out.reserve(container.size() - stock_size + dll.size());
    out.insert(out.end(), container.begin(), container.begin() + 16);
    const u32 size = static_cast<u32>(dll.size());
    const auto* size_bytes = reinterpret_cast<const u8*>(&size);
    out.insert(out.end(), size_bytes, size_bytes + sizeof size);
    out.insert(out.end(), dll.begin(), dll.end());
    out.insert(out.end(), container.begin() + static_cast<std::ptrdiff_t>(pdb_at), container.end());
    return out;
}

// The lift reads the game's own next_node and makes the changed steps itself, so the export's patch comes out of `dll`:
// where it changed a byte the game's is put back, and its section at the end goes. Every other change stays. An exit
// whose name one of those renamed is renamed in `edits` too.
Status without_step_patch(const std::vector<u8>& container, u64 asset, std::vector<StockEdit>& edits, std::vector<u8>& dll) {
    const Result<ScriptModule> stock = ScriptModule::open(container, hex64(asset));
    if (!stock.has_value()) return Status(copied(stock.diagnostics()));
    LiftFacts facts;
    facts.asset = hex64(asset);
    if (const auto lifted = lift_next_node(stock.value(), facts); !lifted.has_value()) return Status(copied(lifted.diagnostics()));
    const Result<NextNodePatch> patch = export_stock_edits(stock.value(), facts.exit_table, edits);
    if (!patch.has_value()) return Status(copied(patch.diagnostics()));
    const std::span<const u8> game = stock.value().dll();
    const std::vector<u8>&    patched = patch.value().image;
    if (dll.size() >= patched.size()) {
        dll.resize(game.size());
        for (std::size_t i = 0; i < game.size(); ++i)
            if (dll[i] == patched[i]) dll[i] = game[i];
    }
    for (StockEdit& e : edits) {
        if (e.pin_key < kExitPinOrdinalCeiling) continue;
        const auto* name = reinterpret_cast<const u8*>(&e.pin_key);
        const auto  at = std::search(game.begin(), game.end(), name, name + sizeof e.pin_key);
        if (at != game.end()) std::memcpy(&e.pin_key, dll.data() + (at - game.begin()), sizeof e.pin_key);
    }
    return {};
}

}  // namespace

std::vector<StockEdit> stock_edits_of(const model::Document& doc, u64 asset) {
    std::vector<StockEdit> out;
    if (const model::StockGraphEdits* row = model::find_stock_graph_edits(doc, asset)) {
        out.reserve(row->ops.size());
        for (const model::StockGraphEdit& op : row->ops)
            out.push_back({static_cast<StockEditKind>(op.kind), op.node, op.pin_key, op.to});
    }
    return out;
}

std::vector<model::StockGraphEdit> stored_stock_edits(std::span<const StockEdit> edits) {
    std::vector<model::StockGraphEdit> out;
    out.reserve(edits.size());
    for (const StockEdit& e : edits) out.push_back({static_cast<u8>(e.kind), e.node, e.pin_key, e.to});
    return out;
}

StockLift lift_changed_script(const model::Document& doc, const std::filesystem::path& corpus, u64 asset, std::span<const u8> dll,
                              const NodeCatalog& catalog) {
    StockLift refused;
    refused.asset = asset;
    auto container = stock_container(corpus, asset);
    if (!container.ok()) refused.reason = container.diagnostics().front().message;
    else if (!container.value()) refused.reason = "the game files don't hold the script";
    if (!refused.reason.empty()) return refused;
    std::vector<StockEdit> edits = stock_edits_of(doc, asset);
    std::vector<u8>        bytes(dll.begin(), dll.end());
    if (!edits.empty()) {
        if (const Status undone = without_step_patch(*container.value(), asset, edits, bytes); !undone.ok()) {
            refused.reason = undone.diagnostics().front().message;
            return refused;
        }
    }
    return lift_stock_script(with_dll(std::move(*container.value()), bytes), asset, catalog, false, true, edits);
}

Result<std::size_t> ship_stock_graph_edits(const model::Document& doc, const std::filesystem::path& corpus,
                                           std::string_view map_name, std::vector<ShippedScript>& shipped,
                                           StoredEditsMutant mutant) {
    for (const model::StockGraphEdits& row : doc.stock_graph_edits) {
        auto container = stock_container(corpus, row.asset);
        if (!container.ok()) return copied(container.diagnostics());
        if (!container.value()) return std::vector<Diagnostic>{no_script(row.asset)};
        // A script the export already ships (re-keyed for a rename, or carrying the project's constant
        // edits) is patched on top of that copy, so both edits reach one module.
        const auto held = std::find_if(shipped.begin(), shipped.end(),
                                       [&](const ShippedScript& s) { return s.source_asset == row.asset; });
        std::vector<u8> bytes = held != shipped.end() ? with_dll(std::move(*container.value()), held->dll)
                                                      : std::move(*container.value());
        auto module = ScriptModule::open(std::move(bytes), hex64(row.asset));
        if (!module.ok()) return copied(module.diagnostics());
        LiftFacts facts;
        facts.asset = hex64(row.asset);
        if (const auto lifted = lift_next_node(module.value(), facts); !lifted.ok()) return copied(lifted.diagnostics());
        const std::vector<StockEdit> edits =
            mutant == StoredEditsMutant::IgnoreStored ? std::vector<StockEdit>{} : stock_edits_of(doc, row.asset);
        auto patch = export_stock_edits(module.value(), facts.exit_table, edits);
        if (!patch.ok()) return copied(patch.diagnostics());
        if (held != shipped.end()) {
            held->dll = std::move(patch.value().image);
            continue;
        }
        auto key = keys::override_alias(map_name, row.asset);
        if (!key.ok()) return copied(key.diagnostics());
        shipped.push_back({row.asset, static_cast<u64>(key.value().hash), std::move(patch.value().image), 0});
    }
    return doc.stock_graph_edits.size();
}

}  // namespace echo::script
