#include <echo/distribution/owned_dir.hpp>
#include <echo/foundation/primitives.hpp>

#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace echo::dist {
namespace {

namespace fs = std::filesystem;

Diagnostic foreign(const fs::path& dir, const std::string& why) {
    return {Severity::Blocking, "SETUP.DIR_FOREIGN",
            echo::path_utf8(dir) + " " + why + ", so the editor will not write into it or delete it. Move it aside or remove it yourself, then try again",
            echo::path_utf8(dir), {}};
}

// A link or junction is never treated as the editor's folder: removing through it would empty its target.
bool is_plain_directory(const fs::path& dir) {
    std::error_code ec;
    return fs::symlink_status(dir, ec).type() == fs::file_type::directory;
}

}  // namespace

fs::path owner_marker(const fs::path& dir) { return dir / kOwnerMarkerName; }

bool is_owned_dir(const fs::path& dir) {
    std::error_code ec;
    return is_plain_directory(dir) && fs::is_regular_file(owner_marker(dir), ec);
}

Status make_owned_dir(const fs::path& dir) {
    std::error_code ec;
    if (fs::exists(fs::symlink_status(dir, ec))) {
        if (is_owned_dir(dir)) return Status{};
        if (!is_plain_directory(dir)) return Status({foreign(dir, "is not a plain folder")});
        if (!fs::is_empty(dir, ec) || ec) return Status({foreign(dir, "already holds files the editor did not put there")});
    }
    fs::create_directories(dir, ec);
    if (!ec) std::ofstream(owner_marker(dir), std::ios::binary) << "This folder was made by EchoConstruct for its own files; it may delete it.\n";
    if (ec || !fs::is_regular_file(owner_marker(dir), ec)) {
        return Status({{Severity::Blocking, "SETUP.DIR_WRITE", "could not create " + echo::path_utf8(dir) + (ec ? ": " + ec.message() : std::string()),
                        echo::path_utf8(dir), {}}});
    }
    return Status{};
}

Status remove_owned_dir(const fs::path& dir) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(dir, ec))) return Status{};
    if (!is_owned_dir(dir)) return Status({foreign(dir, "was not made by the editor (it has no " + echo::path_utf8(fs::path(kOwnerMarkerName)) + " file)")});
    // The marker goes last, so a removal that stops partway leaves a folder still known as the editor's.
    const fs::path marker = owner_marker(dir);
    std::vector<fs::path> contents;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename() != marker.filename()) contents.push_back(it->path());
    }
    for (const fs::path& entry : contents) {
        if (!ec) fs::remove_all(entry, ec);
    }
    if (!ec) fs::remove(marker, ec);
    if (!ec) fs::remove(dir, ec);
    if (ec) {
        return Status({{Severity::Blocking, "SETUP.DIR_WRITE",
                        "could not remove " + echo::path_utf8(dir) + ": " + ec.message() + "; close any program using it and try again", echo::path_utf8(dir), {}}});
    }
    return Status{};
}

}  // namespace echo::dist
