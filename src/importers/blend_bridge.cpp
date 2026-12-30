#include <echo/importers/blend_bridge.hpp>

#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>

#include <windows.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include <export_glb_script.hpp>

#include "mesh/readers.hpp"

namespace echo::importers {
namespace fs = std::filesystem;
namespace {

Status refused(std::string code, std::string message, const fs::path& subject) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), echo::path_utf8(subject), {}});
    return status;
}

// "Blender 4.10" sorts above "Blender 4.2": compare the dotted numbers, not the text.
std::vector<int> version_of(const std::wstring& folder) {
    std::vector<int> parts;
    int  value = 0;
    bool in_number = false;
    for (wchar_t c : folder) {
        if (c >= L'0' && c <= L'9') {
            value = value * 10 + (c - L'0');
            in_number = true;
        } else if (in_number) {
            parts.push_back(value);
            value = 0;
            in_number = false;
        }
    }
    if (in_number) parts.push_back(value);
    return parts;
}

std::optional<fs::path> environment_path(const wchar_t* name) {
    wchar_t value[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(name, value, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return std::nullopt;
    return fs::path(value);
}

std::string quoted(const fs::path& p) { return "\"" + echo::path_utf8(p) + "\""; }

std::string tail_of(const fs::path& log, std::size_t max_chars) {
    std::ifstream in(log, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.size() > max_chars) text = "..." + text.substr(text.size() - max_chars);
    return text;
}

// Run by Blender for a model it reads and the editor does not (FBX, packed glTF): opens the file into an empty
// scene, prints every outside file the model draws from, then runs the editor's GLB export on the scene.
constexpr char kOpenModelScript[] = R"EMK2PY(import json
import os
import runpy
import sys
import urllib.parse

import bpy

out, source = sys.argv[sys.argv.index("--") + 1:][:2]
bpy.ops.wm.read_factory_settings(use_empty=True)
if source.lower().endswith(".fbx"):
    try:
        result = bpy.ops.wm.fbx_import(filepath=source)
    except AttributeError:
        result = bpy.ops.import_scene.fbx(filepath=source)
else:
    result = bpy.ops.import_scene.gltf(filepath=source)
    if source.lower().endswith(".gltf"):
        with open(source, encoding="utf-8-sig") as f:
            doc = json.load(f)
        for item in doc.get("buffers", []) + doc.get("images", []):
            uri = item.get("uri", "")
            if uri and not uri.startswith("data:"):
                print("EMK2_DEPENDS " + os.path.join(os.path.dirname(source), urllib.parse.unquote(uri)))
if "FINISHED" not in result or not any(o.type == "MESH" for o in bpy.data.objects):
    print("EMK2_NOTHING_READ Blender found no model in " + os.path.basename(source))
    sys.exit(1)
for image in bpy.data.images:
    path = bpy.path.abspath(image.filepath)
    if image.packed_file is None and os.path.isfile(path):
        print("EMK2_DEPENDS " + path)
sys.stdout.flush()
runpy.run_path(os.path.join(os.path.dirname(os.path.abspath(__file__)), "emk2_export_glb.py"))
)EMK2PY";

// Run before Blender opens the model: opening it makes Blender look for every library and picture it names, also on
// other computers. In a .blend a leading "//" means the file's own folder.
constexpr char kOutsideFilesScript[] = R"EMK2PY(import gzip
import io
import json
import re
import sys
import urllib.parse

source, drives = sys.argv[sys.argv.index("--") + 1:][1:3]
drives = drives.strip("-")


def refuse(name):
    print("EMK2_OUTSIDE " + name)
    sys.stdout.flush()
    sys.exit(1)


with open(source, "rb") as f:
    data = f.read()
kind = source.lower().rsplit(".", 1)[-1]
if kind in ("gltf", "glb"):
    if data[:4] == b"glTF":
        data = data[20:20 + int.from_bytes(data[12:16], "little")]
    doc = json.loads(data.decode("utf-8-sig"))
    for item in doc.get("buffers", []) + doc.get("images", []):
        uri = item.get("uri", "")
        if uri.startswith("data:"):
            continue
        for name in (uri, urllib.parse.unquote(uri)):
            name = name.strip()
            if re.match(r"[\\/]{2}|\w{2,}:", name) or (name[1:2] == ":" and name[0].upper() in drives):
                refuse(name)
else:
    if data[:2] == b"\x1f\x8b":
        data = gzip.decompress(data)
    elif data[:4] == b"\x28\xb5\x2f\xfd":
        import zstandard
        with zstandard.ZstdDecompressor().stream_reader(io.BytesIO(data), read_across_frames=True) as f:
            data = f.read()
    slashes = rb"(?:\\[\\/]|/\\)" if kind == "blend" else rb"[\\/]{2}"
    end = rb"(?=\x00)" if kind == "blend" else rb""
    text = rb"[^\x00-\x1f\"<>|*]"
    found = re.search(rb"(?<![\w:./\\ -])" + slashes + rb"[\w?.$-]+[\\/]" + text + rb"+" + end, data)
    if found is None and drives:
        found = re.search(rb"(?<!\w)(?i:[" + drives.encode() + rb"]):[\\/]" + text + rb"+?\.\w{2,5}" + end, data)
    if found is not None:
        refuse(found.group().decode("utf-8", "replace")[:200])
)EMK2PY";

std::string lower_extension(const fs::path& file) {
    std::string ext = echo::path_utf8(file.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

bool write_script(const fs::path& script, std::string_view text) {
    std::ofstream out(script, std::ios::binary | std::ios::trunc);
    out << text;
    return static_cast<bool>(out);
}

// One line of a conversion's stamp: the file with its size and write time, or the path alone when it is gone.
std::string file_state(const fs::path& file) {
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) return echo::path_utf8(file);
    const auto written = fs::last_write_time(file, ec).time_since_epoch().count();
    return echo::path_utf8(file) + '\t' + std::to_string(size) + '\t' + std::to_string(written);
}

std::vector<std::string> lines_after(const fs::path& log, std::string_view marker) {
    std::vector<std::string> found;
    std::ifstream            in(log);
    for (std::string line; std::getline(in, line);) {
        if (!line.starts_with(marker)) continue;
        if (line.back() == '\r') line.pop_back();
        found.push_back(line.substr(marker.size()));
    }
    return found;
}

// True when the GLB beside `stamp` was converted by this Blender from `source` and no file it drew from has
// changed since: the stamp lists Blender, the source and every outside file the conversion read.
bool conversion_is_current(const fs::path& stamp, const fs::path& blender, const fs::path& source) {
    std::ifstream            in(stamp, std::ios::binary);
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) lines.push_back(std::move(line));
    if (lines.size() < 2 || lines[0] != file_state(blender)) return false;
    if (mesh::import_mutant("bridge-cache-stale")) return lines[1].starts_with(echo::path_utf8(source) + '\t');
    if (lines[1] != file_state(source)) return false;
    return std::all_of(lines.begin() + 2, lines.end(), [](const std::string& line) {
        return line == file_state(echo::path_from_utf8(line.substr(0, line.find('\t'))));
    });
}

Status light_notes(const fs::path& log, const fs::path& source) {
    Status exported;
    for (const std::string& rest : lines_after(log, "EMK2_SKIPPED_LIGHT ")) {
        const std::size_t space = rest.find(' ');
        const std::string type = rest.substr(0, space);
        const std::string name = space == std::string::npos ? std::string() : rest.substr(space + 1);
        exported.add({Severity::Info, "IMP.BLEND.LIGHT_SKIPPED",
                      "Light '" + name + "' is a " + type + " light, which the game has no match for, so it was not imported.",
                      echo::path_utf8(source), {}});
    }
    return exported;
}

}  // namespace

std::optional<fs::path> find_blender() {
    std::error_code ec;
    if (const std::optional<fs::path> env = environment_path(L"ECHO_BLENDER")) {
        // ECHO_BLENDER=none: this PC is treated as having no Blender.
        if (*env == "none") return std::nullopt;
        if (fs::is_regular_file(*env, ec)) return env;
    }

    std::optional<fs::path> newest;
    std::vector<int>        newest_version;
    for (const wchar_t* root_var : {L"ProgramW6432", L"ProgramFiles"}) {
        const std::optional<fs::path> root = environment_path(root_var);
        if (!root) continue;
        const fs::path foundation = *root / "Blender Foundation";
        if (!fs::is_directory(foundation, ec)) continue;
        for (const fs::directory_entry& entry : fs::directory_iterator(foundation, ec)) {
            const fs::path exe = entry.path() / "blender.exe";
            if (!fs::is_regular_file(exe, ec)) continue;
            std::vector<int> version = version_of(entry.path().filename().wstring());
            if (!newest || version > newest_version) {
                newest = exe;
                newest_version = std::move(version);
            }
        }
        if (newest) return newest;
    }

    wchar_t found[MAX_PATH]{};
    if (SearchPathW(nullptr, L"blender.exe", nullptr, MAX_PATH, found, nullptr) != 0) {
        return fs::path(found);
    }
    return std::nullopt;
}

// `source` is a .blend, or any other model Blender reads (.fbx, packed glTF). A .blend is exported on every call.
// Another model's GLB is kept and reused until the source, a file it draws from, or Blender itself changes: a
// conversion costs a Blender start, seconds, and a reimport of an unchanged file should cost none.
Status export_blend_to_glb(const fs::path& blender, const fs::path& source, const fs::path& out_glb,
                           std::chrono::seconds timeout) {
    std::error_code ec;
    const fs::path work = out_glb.parent_path();
    fs::create_directories(work, ec);
    const bool     is_blend = lower_extension(source) == ".blend";
    const fs::path export_script = work / "emk2_export_glb.py";
    const fs::path open_script = work / "emk2_open_model.py";
    const fs::path outside_script = work / "emk2_outside_files.py";
    const fs::path log = work / (out_glb.stem() += ".blender.log");
    const fs::path stamp = work / (out_glb.stem() += ".converted");
    if (!is_blend && fs::is_regular_file(out_glb, ec) && conversion_is_current(stamp, blender, source)) {
        return light_notes(log, source);
    }
    if (!write_script(outside_script, kOutsideFilesScript) || !write_script(export_script, kExportGlbScript) || (!is_blend && !write_script(open_script, kOpenModelScript))) {
        return refused("IMP.BLEND.SCRIPT", "Could not write the Blender export script to "
                                               + echo::path_utf8(export_script) + ".", export_script);
    }
    fs::remove(out_glb, ec);
    fs::remove(stamp, ec);

    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE log_handle = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log_handle == INVALID_HANDLE_VALUE) {
        return refused("IMP.BLEND.LOG", "Could not create " + echo::path_utf8(log) + ".", log);
    }

    // Blender takes its arguments in order. A .blend can carry Python that it would run on open; somebody else's file must not.
    const std::string command = quoted(blender) + " -b --factory-startup --disable-autoexec --python-exit-code 1 --python " + quoted(outside_script)
                                + (is_blend ? " " + quoted(source) + " --python " + quoted(export_script) : " --python " + quoted(open_script))
                                + " -- " + quoted(out_glb) + " " + quoted(source) + " -" + network_drive_letters();
    std::wstring command_line = echo::utf16_from_utf8(command);

    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = log_handle;
    startup.hStdError = log_handle;
    PROCESS_INFORMATION process{};
    const BOOL started = CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, work.wstring().c_str(), &startup,
                                        &process);
    CloseHandle(log_handle);
    if (!started) {
        return refused("IMP.BLEND.LAUNCH",
                       "Blender could not be started (" + echo::path_utf8(blender) + ", error "
                           + std::to_string(GetLastError()) + ").",
                       blender);
    }

    const DWORD waited = WaitForSingleObject(process.hProcess,
                                             static_cast<DWORD>(timeout.count() * 1000));
    DWORD exit_code = 1;
    if (waited == WAIT_TIMEOUT) {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 5000);
    } else {
        GetExitCodeProcess(process.hProcess, &exit_code);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);

    if (waited == WAIT_TIMEOUT) {
        return refused("IMP.BLEND.TIMEOUT",
                       "Blender did not finish exporting " + echo::path_utf8(source.filename()) + " within "
                           + std::to_string(timeout.count()) + " s and was stopped.",
                       source);
    }
    if (exit_code != 0 || !fs::is_regular_file(out_glb, ec) || fs::file_size(out_glb, ec) == 0) {
        if (const std::vector<std::string> outside = lines_after(log, "EMK2_OUTSIDE "); !outside.empty()) {
            return refused("IMP.BLEND.OUTSIDE",
                           echo::path_utf8(source.filename()) + " uses a file on another computer (" + outside.front()
                               + "), so it was not opened. In Blender, choose File > External Data > Pack Resources, make linked "
                                 "objects local, save, and import it again.",
                           source);
        }
        if (is_blend) {
            return refused("IMP.BLEND.EXPORT_FAILED",
                           "Blender could not export " + echo::path_utf8(source.filename())
                               + " to GLB (exit code " + std::to_string(exit_code)
                               + "). Blender said: " + tail_of(log, 600),
                           source);
        }
        return refused("IMP.BLEND.EXPORT_FAILED",
                       "Blender could not open " + echo::path_utf8(source.filename())
                           + ". In your 3D tool, export the model as glTF (.glb) with compression turned off, and "
                             "import that file instead. Blender said: " + tail_of(log, 600),
                       source);
    }
    if (!is_blend) {
        std::string state = file_state(blender) + '\n' + file_state(source) + '\n';
        for (const std::string& path : lines_after(log, "EMK2_DEPENDS ")) state += file_state(echo::path_from_utf8(path)) + '\n';
        // An unwritten stamp only means the next import converts again.
        std::ofstream(stamp, std::ios::binary | std::ios::trunc) << state;
    }
    return light_notes(log, source);
}

}  // namespace echo::importers
