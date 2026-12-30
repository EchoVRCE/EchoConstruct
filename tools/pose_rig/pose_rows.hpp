#pragma once
// The pose file as EchoPoseRig.dll reads it: the fidelity/poses/*.tsv format that echo_editor
// --capture reads (ui::parse_pose_file), re-stated with the standard library only, because the
// plugin links the static CRT and none of the editor. tests/pose_rig_main.cpp holds the two
// parsers to the same answers.
//
//   id<TAB>px,py,pz,qx,qy,qz,qw,fovy[<TAB>note]      '#' lines and blank lines are skipped

#include <charconv>
#include <cmath>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace echo::pose_rig {

struct PoseRow {
    std::string id;
    float       pos[3]{};
    float       quat[4]{0.f, 0.f, 0.f, 1.f};   // x, y, z, w; normalised
    float       fovy{};
    std::string note;
};

namespace detail {

inline std::string_view trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1);
    return text;
}

inline std::vector<std::string_view> split(std::string_view text, char separator) {
    std::vector<std::string_view> cells;
    for (std::size_t start = 0;;) {
        const std::size_t stop = text.find(separator, start);
        cells.push_back(text.substr(start, stop == std::string_view::npos ? std::string_view::npos : stop - start));
        if (stop == std::string_view::npos) return cells;
        start = stop + 1;
    }
}

inline bool parse_float(std::string_view text, float& value) {
    text = trim(text);
    const char* end = text.data() + text.size();
    const auto [stop, failure] = std::from_chars(text.data(), end, value);
    return failure == std::errc{} && stop == end && std::isfinite(value);
}

}  // namespace detail

// False with `error` set (and `out` unspecified) on the first bad row, a duplicate id or no rows.
inline bool parse_pose_rows(std::string_view text, std::vector<PoseRow>& out, std::string& error) {
    constexpr float kPi = 3.14159265358979f;
    out.clear();
    std::size_t line_number = 0;
    for (std::string_view line : detail::split(text, '\n')) {
        ++line_number;
        line = detail::trim(line);
        if (line.empty() || line.front() == '#') continue;
        const std::string                   where = "line " + std::to_string(line_number) + ": ";
        const std::vector<std::string_view> cells = detail::split(line, '\t');
        if (cells.size() < 2 || detail::trim(cells[0]).empty()) {
            error = where + "a pose row is id<TAB>px,py,pz,qx,qy,qz,qw,fovy[<TAB>note]";
            return false;
        }
        const std::vector<std::string_view> fields = detail::split(detail::trim(cells[1]), ',');
        float                               v[8]{};
        if (fields.size() != 8) {
            error = where + "a pose is 8 comma-separated numbers";
            return false;
        }
        for (std::size_t i = 0; i < 8; ++i) {
            if (!detail::parse_float(fields[i], v[i])) {
                error = where + "pose field " + std::to_string(i + 1) + " is not a number";
                return false;
            }
        }
        const float norm = std::sqrt(v[3] * v[3] + v[4] * v[4] + v[5] * v[5] + v[6] * v[6]);
        if (std::fabs(norm - 1.f) > 1e-3f) {
            error = where + "the quaternion is not a unit rotation";
            return false;
        }
        if (!(v[7] > 0.01f && v[7] < kPi - 0.01f)) {
            error = where + "fovy is radians between 0.01 and pi";
            return false;
        }
        PoseRow row;
        row.id = std::string(detail::trim(cells[0]));
        for (const PoseRow& seen : out) {
            if (seen.id == row.id) {
                error = where + "pose id " + row.id + " appears twice";
                return false;
            }
        }
        for (int i = 0; i < 3; ++i) row.pos[i] = v[i];
        for (int i = 0; i < 4; ++i) row.quat[i] = v[3 + i] / norm;
        row.fovy = v[7];
        if (cells.size() > 2) row.note = std::string(detail::trim(cells[2]));
        out.push_back(std::move(row));
    }
    if (out.empty()) {
        error = "the poses file has no pose rows";
        return false;
    }
    return true;
}

// The runner names a rig rung's pose set in this environment variable: the rung id, whose batch row
// lists the pose files staged as plugins\EchoPoseRig\poses\<rung id>.tsv.
inline constexpr const char* kPoseSetEnvVar = "ECHOPOSERIG_POSES";

// A pose set name is a rung id used as a file stem: [A-Za-z0-9_-]+.
inline bool is_pose_set_name(std::string_view name) {
    if (name.empty()) return false;
    for (const char c : name) {
        const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!safe) return false;
    }
    return true;
}

// The pose file, relative to plugins\, for an ECHOPOSERIG_POSES value; empty = the rig stays inert.
// The level is not an input on purpose: two rungs on one level get the poses their own rows list.
inline std::string pose_set_file(std::string_view env_value) {
    if (!is_pose_set_name(env_value)) return {};
    return "EchoPoseRig\\poses\\" + std::string(env_value) + ".tsv";
}

}  // namespace echo::pose_rig
