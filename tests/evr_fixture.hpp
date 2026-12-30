#pragma once
// A made-up EVR-Runtime release signed with a test key, for tests that need one in a made-up game folder.

#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "../src/evr/evr_internal.hpp"
#include "../third_party/monocypher/src/monocypher-ed25519.h"

namespace evr_fixture {

using namespace echo::evr;
using namespace echo::evr::detail;

struct KeyPair {
    std::array<std::uint8_t, 32> open{};
    std::array<std::uint8_t, 64> secret{};
    explicit KeyPair(std::uint8_t fill) {
        std::array<std::uint8_t, 32> seed;
        seed.fill(fill);
        crypto_ed25519_key_pair(secret.data(), open.data(), seed.data());
    }
};
const KeyPair kTestKey(7), kOtherKey(9);

inline std::string base64(const std::uint8_t* bytes, std::size_t size) {
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < size; i += 3) {
        const std::uint32_t group = (bytes[i] << 16) | (i + 1 < size ? bytes[i + 1] << 8 : 0) | (i + 2 < size ? bytes[i + 2] : 0);
        for (int k = 0; k < 4; ++k) out.push_back(i + k <= size ? kAlphabet[(group >> (18 - 6 * k)) & 63] : '=');
    }
    return out;
}

inline std::string escaped(const std::string& text) {
    std::string out;
    for (char c : text) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

inline std::string signed_by(const KeyPair& key, const std::string& manifest, const std::string& label = "RELEASE") {
    std::array<std::uint8_t, 64> signature;
    crypto_ed25519_sign(signature.data(), key.secret.data(), reinterpret_cast<const std::uint8_t*>(manifest.data()), manifest.size());
    return "{\"manifest\": \"" + escaped(manifest) + "\", \"sigs\": [{\"key\": \"" + label + "\", \"sig\": \"" + base64(signature.data(), 64) + "\"}]}";
}

const std::string kUrls = "https://github.com/echo-vrce/EVR-Runtime/releases/download/v1.2.0/";
const std::string kStorage = "https://release-assets.githubusercontent.com/";
const std::string kLoaderBytes = std::string("MZ their loader") + '\0' + "EvrUpdateStatus" + '\0' + "EvrUpdateBootOk" + '\0' + "HidD_GetAttributes" + '\0';
const std::string kOurMapLoader = std::string("MZ ours") + '\0' + "EvrMapLoaderStart" + '\0';
constexpr std::uint64_t kNow = 1'800'000'000;

struct Options {
    std::string version = "1.2.0", channel = "stable", extra_path, extra_url = kUrls + "x";
    std::uint64_t expires = kNow + 1000, extra_size = 1;
    int abi = 1, schema = 1;
};

inline std::string map_loader_bytes = "MZ their map loader";   // no version, so an older one

inline std::map<std::string, std::string> release_files() {
    return {{"evr-runtime.dll", "MZ runtime"}, {"EvrMapLoader.dll", map_loader_bytes}, {"content/echocombat/content.json", "{\"combat\": 1}"}};
}

inline std::string file_row(const std::string& path, const std::string& url, const std::string& sha, std::uint64_t size) {
    return "{\"path\":\"" + escaped(path) + "\",\"url\":\"" + url + "\",\"sha256\":\"" + sha + "\",\"size\":" + std::to_string(size) + ",\"apply\":\"relaunch\"}";
}

inline std::string manifest_text(const Options& o = {}) {
    std::string files;
    for (const auto& [path, bytes] : release_files()) {
        files += (files.empty() ? "" : ",") + file_row(path, kUrls + "pc__" + std::to_string(bytes.size()), sha256_bytes(bytes), bytes.size());
    }
    if (!o.extra_path.empty()) files += "," + file_row(o.extra_path, o.extra_url, sha256_bytes("x"), o.extra_size);
    return "{\"schema\":" + std::to_string(o.schema) + ",\"version\":\"" + o.version + "\",\"channel\":\"" + o.channel + "\",\"commit\":\"c\",\"expires\":" +
           std::to_string(o.expires) + ",\"changelog\":{\"title\":\"T\",\"notes\":[\"n\"],\"images\":[]},\"builds\":[{\"platform\":\"quest\",\"loader_abi\":1,\"files\":[]},"
           "{\"platform\":\"pc\",\"loader_abi\":" + std::to_string(o.abi) + ",\"files\":[" + files + "]}]}";
}

using Tree = std::map<std::string, std::string>;
inline void add_tree(const fs::path& dir, const fs::path& top, Tree& tree) {
    for (const auto& entry : fs::directory_iterator(dir)) {
        const std::string name = echo::path_utf8(entry.path().lexically_relative(top));
        if (is_link(entry.path())) tree[name] = "link";
        else if (entry.is_directory()) {
            tree[name] = "dir";
            add_tree(entry.path(), top, tree);
        } else tree[name] = sha256_file(entry.path());
    }
}
inline Tree tree_of(const fs::path& top) {
    Tree tree;
    add_tree(top, top, tree);
    return tree;
}

inline void put_file(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
}

// The runtime as an install leaves it in `bin`, and what makes the editor's checks accept it.
inline Seams put_runtime(const fs::path& bin) {
    const std::string version = Options{}.version;
    const fs::path    release_dir = version_dir(bin, version);
    for (const auto& [path, bytes] : release_files()) put_file(release_dir / path, bytes);
    put_file(release_dir / kManifestFile, signed_by(kTestKey, manifest_text()));
    put_file(plugins_dir(bin) / "state.json", new_state(version));
    put_file(bin / kLoaderDll, kLoaderBytes);
    Seams seams;
    seams.key = kTestKey.open;
    seams.loader = {kUrls + "hid.dll", sha256_bytes(kLoaderBytes), kLoaderBytes.size(), 1};
    seams.now = std::chrono::system_clock::time_point(std::chrono::seconds(kNow));
    return seams;
}

}  // namespace evr_fixture
