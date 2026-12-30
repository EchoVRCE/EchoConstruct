#include <echo/assembler/canvas_stage.hpp>

#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/foundation/primitives.hpp>
#include <algorithm>

namespace echo {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kCanvasDir = "CUICanvasResourceWin10";

std::vector<Diagnostic> refuse(std::string code, std::string message, std::string subject) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt}};
}

std::string canvas_called(u64 asset) { return foundation::id_name(asset, foundation::IdKind::Asset); }

bool read_file(const fs::path& path, std::vector<u8>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

}  // namespace

Result<std::vector<u8>> apply_canvas_edits(std::span<const u8> stock, std::span<const model::CanvasFieldEdit> edits) {
    return apply_canvas_edits(stock, 0, edits, {});
}

Result<std::vector<u8>> apply_canvas_edits(std::span<const u8> stock, u64 stock_id, std::span<const model::CanvasFieldEdit> edits,
                                           const codecs::CanvasBytesLookup& donors) {
    // An element whose fields this game's canvas does not prove (the screen changed under the edit) loses its field
    // edits with a Warning, so one stale element never blocks the whole export. Each pass drops one element.
    std::vector<model::CanvasFieldEdit> kept(edits.begin(), edits.end());
    std::vector<Diagnostic>             dropped;
    for (;;) {
        Result<codecs::CanvasDoc> doc = codecs::apply_canvas_edits_doc(stock, stock_id, kept, donors);
        if (!doc.ok()) {
            const auto stale = std::find_if(doc.diagnostics().begin(), doc.diagnostics().end(), [](const Diagnostic& d) {
                return d.severity == Severity::Blocking && d.code == "CANVAS.NOT_PROVEN" && d.subject_kind == foundation::IdKind::Element;
            });
            const auto field_edit_of = [&](const model::CanvasFieldEdit& e) {
                return stale != doc.diagnostics().end() && e.element == stale->subject_id && e.path != codecs::kCanvasAddPath
                       && e.path != codecs::kButtonActionPath && e.path != codecs::kUniqueButtonPath;
            };
            if (stale == doc.diagnostics().end() || std::erase_if(kept, field_edit_of) == 0)
                return std::vector<Diagnostic>(doc.diagnostics().begin(), doc.diagnostics().end());
            Diagnostic left_out{Severity::Warning, "CANVAS.NOT_PROVEN",
                                "The changes to element " + codecs::canvas_element_shown(stale->subject_id) + " were left out of the export: this game's "
                                    "version of the screen does not have the settings they change.",
                                stale->subject, std::nullopt};
            left_out.subject_id = stale->subject_id;
            left_out.subject_kind = stale->subject_kind;
            dropped.push_back(std::move(left_out));
            continue;
        }
        Result<std::vector<u8>> bytes = codecs::encode_canvas(doc.value());
        if (!bytes.ok()) return bytes;
        Result<std::vector<u8>> out = codecs::apply_unique_names(bytes.value(), kept);
        for (const Diagnostic& d : doc.diagnostics()) out.add(d);
        for (Diagnostic& d : dropped) out.add(std::move(d));
        return out;
    }
}

static codecs::CanvasBytesLookup corpus_canvases(std::map<u64, fs::path> files) {
    return [files = std::move(files)](u64 canvas) -> std::optional<std::vector<u8>> {
        const auto file = files.find(canvas);
        std::vector<u8> bytes;
        if (file == files.end() || !read_file(file->second, bytes)) return std::nullopt;
        return bytes;
    };
}

std::map<u64, fs::path> canvas_files(const fs::path& corpus) {
    std::map<u64, fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator it(corpus / kCanvasDir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        out.emplace(data_name_key(echo::path_utf8(it->path().stem())), it->path());
    }
    return out;
}

Result<u32> write_edited_canvases(const model::Document& doc, const fs::path& corpus, const fs::path& out_dir,
                                  std::string_view mutant) {
    const std::vector<u64> assets = model::edited_canvas_assets(doc.canvas_edits);
    if (assets.empty()) return u32{0};
    if (const model::Actor* actor = codecs::unpressable_button_screen(doc)) {
        return refuse("CANVAS.NOT_PRESSABLE",
                      "a screen on " + persistence::shown_actor_name(actor->name) + " holds an added button, but its object has no pointer interface, "
                      "so the game would refuse the level. Remove the button or add it to a screen that takes presses.",
                      actor->name);
    }
    const std::map<u64, fs::path> files = canvas_files(corpus);
    const fs::path dir = out_dir / kCanvasDir;
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return refuse("CANVAS.EXPORT_DIR", "could not create " + echo::path_utf8(dir) + ": " + ec.message(), echo::path_utf8(dir));
    u32 written = 0;
    std::vector<Diagnostic> notes;
    for (const u64 asset : assets) {
        const u64  source = model::canvas_source(doc, asset);
        const auto file = files.find(source);
        if (file == files.end()) {
            return refuse("CANVAS.NO_STOCK", "the game install has no canvas " + canvas_called(asset) + " to apply the edits to",
                          canvas_called(asset));
        }
        std::vector<u8> stock;
        if (!read_file(file->second, stock)) {
            return refuse("CANVAS.READ", "could not read " + echo::path_utf8(file->second), canvas_called(asset));
        }
        std::vector<u8> bytes = stock;
        if (mutant != "ignore-edits") {
            Result<std::vector<u8>> edited = apply_canvas_edits(stock, source, model::canvas_edits_of(doc, asset), corpus_canvases(files));
            if (!edited.ok()) return std::vector<Diagnostic>(edited.diagnostics().begin(), edited.diagnostics().end());
            notes.insert(notes.end(), edited.diagnostics().begin(), edited.diagnostics().end());
            bytes = std::move(edited.value());
        }
        const fs::path target = dir / (source == asset ? file->second.filename()
                                                       : (fs::path() / foundation::HexKey(asset, foundation::k0xHex16)) += file->second.extension());
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out)
            return refuse("CANVAS.WRITE",
                          "could not write the edited canvas " + canvas_called(asset) + " into " + echo::path_utf8(dir) +
                              "; check that the folder is writable and the disk has room",
                          canvas_called(asset));
        ++written;
    }
    Result<u32> result(written);
    for (Diagnostic& d : notes) result.add(std::move(d));
    return result;
}

u64 canvas_resource_type() { return static_cast<u64>(rad_hash(kCanvasDir)); }

Result<std::vector<EditedCanvas>> edited_canvas_copies(const model::Document& doc, const fs::path& corpus,
                                                       std::span<const u64> shown, std::string_view mutant) {
    std::vector<EditedCanvas> out;
    std::vector<Diagnostic>   notes;
    std::map<u64, fs::path>   files;
    for (const u64 asset : model::edited_canvas_assets(doc.canvas_edits)) {
        const u64 source = model::canvas_source(doc, asset);
        if (source == asset || !std::binary_search(shown.begin(), shown.end(), asset)) continue;
        if (files.empty()) files = canvas_files(corpus);
        const auto file = files.find(source);
        if (file == files.end()) {
            return refuse("CANVAS.NO_STOCK", "the game install has no canvas " + canvas_called(source) + ", which the edited screen "
                                                 + canvas_called(asset) + " starts from", canvas_called(asset));
        }
        std::vector<u8> stock;
        if (!read_file(file->second, stock)) return refuse("CANVAS.READ", "could not read " + echo::path_utf8(file->second), canvas_called(asset));
        if (mutant == "ignore-edits") {
            out.push_back({asset, std::move(stock)});
            continue;
        }
        Result<std::vector<u8>> edited = apply_canvas_edits(stock, source, model::canvas_edits_of(doc, asset), corpus_canvases(files));
        if (!edited.ok()) return std::vector<Diagnostic>(edited.diagnostics().begin(), edited.diagnostics().end());
        notes.insert(notes.end(), edited.diagnostics().begin(), edited.diagnostics().end());
        out.push_back({asset, std::move(edited.value())});
    }
    Result<std::vector<EditedCanvas>> result(std::move(out));
    for (Diagnostic& d : notes) result.add(std::move(d));
    return result;
}

Result<std::vector<EditedCanvas>> edited_stock_canvases(const model::Document& doc, const fs::path& corpus, std::string_view mutant) {
    std::vector<EditedCanvas> out;
    std::vector<Diagnostic>   notes;
    std::map<u64, fs::path>   files;
    for (const u64 asset : model::edited_canvas_assets(doc.canvas_edits)) {
        if (model::canvas_source(doc, asset) != asset) continue;
        if (files.empty()) files = canvas_files(corpus);
        const auto file = files.find(asset);
        if (file == files.end()) return refuse("CANVAS.NO_STOCK", "the game install has no canvas " + canvas_called(asset) + " to apply the edits to", canvas_called(asset));
        std::vector<u8> stock;
        if (!read_file(file->second, stock)) return refuse("CANVAS.READ", "could not read " + echo::path_utf8(file->second), canvas_called(asset));
        if (mutant == "ignore-edits") {
            out.push_back({asset, std::move(stock)});
            continue;
        }
        Result<std::vector<u8>> edited = apply_canvas_edits(stock, asset, model::canvas_edits_of(doc, asset), corpus_canvases(files));
        if (!edited.ok()) return std::vector<Diagnostic>(edited.diagnostics().begin(), edited.diagnostics().end());
        notes.insert(notes.end(), edited.diagnostics().begin(), edited.diagnostics().end());
        out.push_back({asset, std::move(edited.value())});
    }
    Result<std::vector<EditedCanvas>> result(std::move(out));
    for (Diagnostic& d : notes) result.add(std::move(d));
    return result;
}

}  // namespace echo
