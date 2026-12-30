#include "graph_files.hpp"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <iterator>
#include <span>
#include <utility>

#include <echo/foundation/primitives.hpp>
#include <echo/persistence/derived_marks.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <ui/app_jobs.hpp>
#include <ui/game_guard.hpp>
#include <ui/session.hpp>

namespace echo::agent {
namespace {

namespace fs = std::filesystem;

std::vector<Diagnostic> refusal(std::string code, std::string message) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}};
}

// Empty when the game's files can't be compared with: write_graph_file then refuses.
script::StockBlockIn block_check(const GraphExport& job, std::shared_ptr<dist::HashProgress> progress) {
    if (job.corpus.empty()) return {};
    Result<std::shared_ptr<const ui::GameGuard>> game = ui::kept_game_guard(job.corpus, job.hash_cache, std::move(progress));
    if (!game.has_value()) return {};
    return [game = std::move(game.value())](std::span<const u8> bytes) { return game->facts->find_stock_block(bytes).has_value(); };
}

}  // namespace

script::ObjectNameOf names_in(const model::Document& doc) {
    return [&doc](u64 actor_id) {
        for (const model::Actor& a : doc.actors) {
            if (static_cast<u64>(a.id) == actor_id) return a.name;
        }
        return std::string();
    };
}

script::ObjectByName lookup_in(const model::Document& doc) {
    return [&doc](std::string_view name) -> std::optional<u64> {
        std::optional<u64> found;
        for (const model::Actor& a : doc.actors) {
            if (a.name != name) continue;
            if (found) return std::nullopt;
            found = static_cast<u64>(a.id);
        }
        return found;
    };
}

std::string export_refusal(const ui::EditorController& c, std::string_view graph_name, const script::AuthoredGraph& graph) {
    return script::graph_share_refusal(graph, {}, script::StockCheck{{}, script::graph_marked(c.document(), graph_name)});
}

GraphExport graph_export(const ui::EditorController& c, std::string_view graph_name, const script::AuthoredGraph& graph, fs::path file) {
    GraphExport job{graph, {}, script::graph_marked(c.document(), graph_name), c.session().corpus(), ui::game_hashes_file(), std::move(file)};
    script::name_event_literals(job.graph, c.session().project_events());
    for (const model::Actor& a : c.document().actors) job.object_names.emplace(static_cast<u64>(a.id), a.name);
    return job;
}

Status run_graph_export(const GraphExport& job, std::shared_ptr<dist::HashProgress> progress) {
    const auto name_of = [&job](u64 actor_id) {
        const auto found = job.object_names.find(actor_id);
        return found == job.object_names.end() ? std::string() : found->second;
    };
    const script::StockCheck stock{block_check(job, progress), job.marked};
    if (progress && progress->stopped && progress->stopped()) return Status(refusal("SCR.GRAPHFILE.STOPPED", "The export was cancelled."));
    Result<std::string> text = script::write_graph_file(job.graph, name_of, stock);
    if (!text.has_value()) return Status(std::vector<Diagnostic>(text.diagnostics().begin(), text.diagnostics().end()));
    const fs::path& file = job.file;
    fs::path partial = file;
    partial += ".partial";
    std::error_code ec;
    {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        out.write(text.value().data(), static_cast<std::streamsize>(text.value().size()));
        if (!out) {
            fs::remove(partial, ec);
            return Status(refusal("SCR.GRAPHFILE.WRITE", "The graph could not be written to " + echo::path_utf8(file) + "."));
        }
    }
    fs::rename(partial, file, ec);
    if (ec) {
        fs::remove(partial, ec);
        return Status(refusal("SCR.GRAPHFILE.WRITE", "The graph could not be written to " + echo::path_utf8(file) + "."));
    }
    return {};
}

Status game_files_ready(const fs::path& corpus) {
    static std::future<Status>                 reading;
    static std::shared_ptr<dist::HashProgress> progress;
    const auto busy = [] {
        std::string message = "nothing was written yet. The editor is reading the game's files to compare the script with them";
        // `total` stays 0 while the checksums kept from an earlier time still fit.
        if (const u64 total = progress->total; total != 0) {
            char text[160];
            std::snprintf(text, sizeof text, ", %.1f of %.1f GB so far. The first time on a PC it reads all of them, which can take minutes; later it takes seconds",
                          static_cast<double>(progress->read) / 1e9, static_cast<double>(total) / 1e9);
            message += text;
        }
        return Status(refusal("E_BUSY", message + "; retry_after 5000 ms"));
    };
    if (reading.valid()) {
        if (reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return busy();
        if (Status read = reading.get(); !read.ok()) return read;   // the next call reads again
    }
    if (corpus.empty() || ui::game_guard_is_kept(corpus)) return {};
    progress          = std::make_shared<dist::HashProgress>();
    progress->stopped = [] { return ui::app_closing.load(); };
    reading = ui::app_async([corpus, hash_cache = ui::game_hashes_file(), follow = progress] {
        const Result<std::shared_ptr<const ui::GameGuard>> game = ui::kept_game_guard(corpus, hash_cache, follow);
        return Status(std::vector<Diagnostic>(game.diagnostics().begin(), game.diagnostics().end()));
    });
    return busy();
}

Result<ImportedGraph> import_graph(const ui::EditorController& c, const script::NodeCatalog& cat, const script::AuthoredGraph& into,
                                   const fs::path& file, float x, float y) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return refusal("SCR.GRAPHFILE.READ", "The graph file " + echo::path_utf8(file) + " could not be opened.");
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    Result<script::GraphFile> read = script::read_graph_file(text, lookup_in(c.document()));
    if (!read.has_value()) return std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end());
    script::PatternInsert ins = script::insert_graph(cat, into, read.value().graph, x, y);
    if (!ins.edit.graph) return refusal("SCR.GRAPHFILE.INSERT", ins.edit.refusal);
    return ImportedGraph{std::move(ins.edit), std::move(ins.nodes), std::move(read.value().unresolved)};
}

std::string save_pattern_refusal(const ui::EditorController& c, std::string_view graph_name, const script::AuthoredGraph& selection) {
    if (selection.nodes.empty()) return "There are no nodes to save as a pattern.";
    return script::graph_share_refusal(selection, {}, script::StockCheck{{}, script::graph_marked(c.document(), graph_name)});
}

Status save_pattern(const ui::EditorController& c, std::string_view graph_name, const script::AuthoredGraph& selection, const fs::path& folder,
                    std::string_view title) {
    if (std::string why = save_pattern_refusal(c, graph_name, selection); !why.empty()) return Status(refusal("SCR.PATTERN.STOCK", std::move(why)));
    std::error_code ec;
    fs::create_directories(folder, ec);
    script::AuthoredGraph named = selection;
    script::name_event_literals(named, c.session().project_events());
    return script::save_user_pattern(folder, title, named, names_in(c.document()));
}

persist::AuthoredCommand graph_edit_step(const ui::EditorController& c, const std::shared_ptr<script::GraphStore>& store, const std::string& graph_name,
                                         std::shared_ptr<const script::AuthoredGraph> after, std::string label,
                                         const std::optional<model::DerivedMark>& mark, CommandId coalesce) {
    persist::AuthoredCommand edit{std::make_unique<script::GraphEditCommand>(store, graph_name, store->get(graph_name), std::move(after), label, coalesce),
                                  persist::JournaledCommand{std::string(ui::kGraphEditKind), {}}};
    if (!mark) return edit;
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(std::move(edit));
    parts.push_back(persist::author_derived_marks(c.document(), std::span<const model::DerivedMark>(&*mark, 1), label));
    // Two built parts: author_compound cannot refuse them.
    return persist::author_compound(std::move(parts), std::move(label)).value();
}

}  // namespace echo::agent
