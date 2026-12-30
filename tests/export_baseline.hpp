#pragma once

// ★★ THE PINNED EXPORT BASELINE, AND THE BLIND SPOT IT CLOSES.
//
//    Three oracles in this tree claimed the exported package was byte-identical -- persistence
//    sections 2 and 3, and imp_archive's mutation section -- and every one of them compared an
//    export to ANOTHER EXPORT FROM THE SAME BUILD. That detects nondeterminism and edit leakage.
//    It cannot detect a SYSTEMATIC SHIFT: a change that adds one artifact to EVERY package moves
//    both sides equally and passes all three. A comparator that cannot see the change it exists to
//    catch is the shape this project keeps finding, so the baseline moved OUT of the build: it is a
//    committed file, produced by an earlier build, and the suite compares against that.
//
// ★ KEYED BY HASH, NOT BY NAME. Every row addresses its artifact by (type_hash, name_hash) exactly
//   as the shipped index does. A display name would have to be resolved through a roster that can
//   itself change, which would put a second moving part inside the comparator.
//
// ★ REGENERATION IS DELIBERATE AND LOUD. Nothing here rewrites the baseline as a side effect of
//   running: a harness must be asked, by flag, and it says so. A baseline the suite can silently
//   refresh is a baseline that agrees with whatever the code does today.

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <echo/assembler/package.hpp>

namespace echo::testing {

struct ExportRow {
    u64         type{};
    u64         name{};
    u64         layout{};
    std::size_t bytes{};
};

struct ExportSnapshot {
    std::size_t           artifacts{};
    std::size_t           payload_bytes{};
    u64                   image{};
    std::vector<ExportRow> rows;
};

inline std::string hex64_of(u64 v) {
    char b[19];
    std::snprintf(b, sizeof b, "0x%016llX", static_cast<unsigned long long>(v));
    return b;
}

// The snapshot is taken from the SEALED package's own index, so it describes the shipped file
// rather than a re-derivation of it.
inline ExportSnapshot snapshot_of(const Package& package) {
    ExportSnapshot out;
    out.image = package.content_hash();
    for (const Package::IndexEntry& e : package.index()) {
        ++out.artifacts;
        out.payload_bytes += e.bytes;
        out.rows.push_back({static_cast<u64>(e.type), static_cast<u64>(e.name),
                            static_cast<u64>(e.layout), e.bytes});
    }
    std::sort(out.rows.begin(), out.rows.end(), [](const ExportRow& a, const ExportRow& b) {
        return a.type != b.type ? a.type < b.type : a.name < b.name;
    });
    return out;
}

inline std::string to_text(const std::string& level, const ExportSnapshot& s) {
    std::ostringstream o;
    o << "LEVEL\t" << level << "\tARTIFACTS\t" << s.artifacts << "\tPAYLOAD\t" << s.payload_bytes
      << "\tIMAGE\t" << hex64_of(s.image) << "\n";
    for (const ExportRow& r : s.rows) {
        o << "ARTIFACT\t" << level << "\t" << hex64_of(r.type) << "\t" << hex64_of(r.name) << "\t"
          << hex64_of(r.layout) << "\t" << r.bytes << "\n";
    }
    return o.str();
}

inline bool read_baseline(const std::filesystem::path& path, const std::string& level,
                          ExportSnapshot& out, std::string& error) {
    std::ifstream f(path);
    if (!f) {
        error = "no pinned baseline at " + path.string();
        return false;
    }
    bool found = false;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::istringstream in(line);
        std::string tag, lvl;
        in >> tag >> lvl;
        if (lvl != level) continue;
        if (tag == "LEVEL") {
            std::string a, p, i;
            in >> a >> out.artifacts >> p >> out.payload_bytes >> i;
            std::string image;
            in >> image;
            out.image = std::strtoull(image.c_str() + 2, nullptr, 16);
            found = true;
        } else if (tag == "ARTIFACT") {
            std::string t, n, l;
            ExportRow row;
            in >> t >> n >> l >> row.bytes;
            row.type = std::strtoull(t.c_str() + 2, nullptr, 16);
            row.name = std::strtoull(n.c_str() + 2, nullptr, 16);
            row.layout = std::strtoull(l.c_str() + 2, nullptr, 16);
            out.rows.push_back(row);
        }
    }
    if (!found) error = "the pinned baseline has no rows for level '" + level + "'";
    return found;
}

// Every way the two can differ, named. An empty result is the only pass.
inline std::vector<std::string> differences(const ExportSnapshot& pinned,
                                            const ExportSnapshot& now) {
    std::vector<std::string> out;
    if (pinned.artifacts != now.artifacts) {
        out.push_back("artifact COUNT " + std::to_string(pinned.artifacts) + " -> "
                      + std::to_string(now.artifacts));
    }
    if (pinned.payload_bytes != now.payload_bytes) {
        out.push_back("payload BYTES " + std::to_string(pinned.payload_bytes) + " -> "
                      + std::to_string(now.payload_bytes));
    }
    if (pinned.image != now.image) {
        out.push_back("IMAGE hash " + hex64_of(pinned.image) + " -> " + hex64_of(now.image));
    }
    for (const ExportRow& a : pinned.rows) {
        const auto hit = std::find_if(now.rows.begin(), now.rows.end(), [&](const ExportRow& b) {
            return b.type == a.type && b.name == a.name;
        });
        if (hit == now.rows.end()) {
            out.push_back("artifact GONE " + hex64_of(a.type) + "/" + hex64_of(a.name));
        } else if (hit->bytes != a.bytes || hit->layout != a.layout) {
            out.push_back("artifact MOVED " + hex64_of(a.type) + " " + std::to_string(a.bytes)
                          + " B -> " + std::to_string(hit->bytes) + " B");
        }
    }
    for (const ExportRow& b : now.rows) {
        const auto hit = std::find_if(pinned.rows.begin(), pinned.rows.end(),
                                      [&](const ExportRow& a) {
                                          return b.type == a.type && b.name == a.name;
                                      });
        if (hit == pinned.rows.end()) {
            out.push_back("artifact ADDED " + hex64_of(b.type) + "/" + hex64_of(b.name) + " "
                          + std::to_string(b.bytes) + " B");
        }
    }
    return out;
}

}  // namespace echo::testing
