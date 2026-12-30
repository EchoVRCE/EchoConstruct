#include "codegen_internal.hpp"

#include <echo/scripting/timeline_clips.hpp>

#include <cmath>
#include <cstdio>

namespace echo::script::detail {
namespace {

std::optional<u64> port_bits(const NodeInstance& n, std::string_view port) {
    for (const auto& [name, v] : n.port_values) {
        if (name == port && !v.is_rdata) return v.bits;
    }
    return std::nullopt;
}

std::string i64_text(i64 v) { return "static_cast<i64>(" + std::to_string(v) + "LL)"; }

}  // namespace

Result<std::optional<ClipWindow>> clip_window(const NodeInstance& n) {
    const auto start = port_bits(n, kClipStartPort), end = port_bits(n, kClipEndPort), length = port_bits(n, kClipLengthPort),
               fps = port_bits(n, kClipFpsPort);
    if (!start && !end && !length && !fps) return std::optional<ClipWindow>{};
    if (!start || !end || !length || !fps || *fps > 0xFFFFFFFFull) {
        return std::vector{block("SCR.CODEGEN.TIMELINE", node_name(n.id),
                                 node_name(n.id) + " carries part of a timeline clip's window; a clip needs its start, end, length "
                                                   "and frame rate.")};
    }
    const ClipWindow w{static_cast<i64>(*start), static_cast<i64>(*end), static_cast<i64>(*length),
                       std::bit_cast<float>(static_cast<u32>(*fps))};
    if (!std::isfinite(w.fps) || w.fps < 0.0f) {
        return std::vector{block("SCR.CODEGEN.TIMELINE", node_name(n.id), node_name(n.id) + "'s clip has no usable frame rate.")};
    }
    return std::optional<ClipWindow>{w};
}

std::string timeline_symbol(NodeId id) { return "execute_timeline_" + hex64(id.raw).substr(2); }
std::string timeline_node_symbol(NodeId id) { return timeline_symbol(id) + "_node"; }

std::string float_literal(float v) {
    char b[48];
    std::snprintf(b, sizeof b, "%af", static_cast<double>(v));
    return b;
}

// NRadMath::SampleBezierCurveClamped, as stock's body computes it (0857cf65a1af60b8): the same
// operations in the same order, so /O2 under the default /fp:precise gives the same bits.
void emit_curve_sampler(std::ostream& o) {
    o << "static float sample_curve(const float* k, int n, float lo, float hi, float x) {\n"
         "    if (x > hi) x = hi;\n"
         "    if (lo > x) x = lo;\n"
         "    int i = 0;\n"
         "    while (i < n && x > k[i]) i += 6;\n"
         "    if (i >= n) return k[n - 5];\n"
         "    const int p = i - 6 < 0 ? 0 : i - 6;\n"
         "    if (i == p) return k[p + 1];\n"
         "    const float t = (x - k[p]) / (k[i] - k[p]), s = 1.0f - t;\n"
         "    const float a = t * k[i + 1] + s * k[i + 3], b = t * k[i + 3] + s * k[p + 5], c = t * k[p + 5] + s * k[p + 1];\n"
         "    const float d = a * t + s * b, e = c * s + b * t;\n"
         "    return d * t + e * s;\n"
         "}\n\n";
}

Status clip_samples(const NodeInstance& n, const ClipWindow& w, std::span<const ExpressionRoot* const> curves,
                    const std::function<std::string(std::string_view)>& member, std::vector<std::string>& lines) {
    Status st;
    if (curves.empty()) return st;
    lines.push_back("const float frame = static_cast<float>(t.graph->gametime - t.timelinestarttime) * " + float_literal(w.fps) +
                    " / 1e6f;");
    for (std::size_t c = 0; c < curves.size(); ++c) {
        const auto curve = parse_curve_body(curves[c]->body);
        bool finite = curve.has_value() && std::isfinite(curve->lo) && std::isfinite(curve->hi);
        std::string keys;
        for (const TimelineKey& k : curve ? curve->keys : std::vector<TimelineKey>{}) {
            for (const float v : {k.frame, k.value, k.in_frame, k.in_value, k.out_frame, k.out_value}) {
                finite = finite && std::isfinite(v);
                keys += (keys.empty() ? "" : ", ") + float_literal(v);
            }
        }
        if (!finite) {
            st.add(block("SCR.CODEGEN.TIMELINE", node_name(n.id),
                         node_name(n.id) + " -> '" + curves[c]->dst.port + "' is a curve that is not a finite clamp and key list."));
            continue;
        }
        const std::string table = "keys" + std::to_string(c);
        lines.push_back("static const float " + table + "[] = {" + keys + "};");
        lines.push_back("n." + member(curves[c]->dst.port) + " = sample_curve(" + table + ", " + std::to_string(curve->keys.size() * 6) +
                        ", " + float_literal(curve->lo) + ", " + float_literal(curve->hi) + ", frame);");
    }
    return st;
}

// The tail of stock's clip node body: the node's own result reaches the SPAWN_WAIT through the thread's
// timeline_result, once, and the clip's thread itself always leaves by 0.
void emit_clip_execute(std::ostream& o) {
    o << "    const i64 r = n.Execute(t);\n"
         "    if (r == -1) return -1;\n"
         "    if (r != 0 && t.timeline_sentinel && *t.timeline_result == 0) *t.timeline_result = r;\n"
         "    return 0;\n"
         "}\n";
}

// The clip's thread entry, as all four compiler skeletons of stock's wrapper read (LIFTG5): wait for
// the window, run the node while it is open, hold the thread until its end. `aborting` is the byte the
// stock test reads at graph+0x60, copied as is.
void emit_clip_wrapper(std::ostream& o, NodeId id, const ClipWindow& w) {
    const std::string body = timeline_node_symbol(id);
    o << "extern \"C\" i64 " << timeline_symbol(id) << "(EXECUTION_THREAD& t) {\n"
      << "    EXECUTION_GRAPH* g = t.graph;\n"
      << "    if (t.endtime == -1) t.endtime = t.timelinestarttime + " << i64_text(w.end_us) << ";\n"
      << "    if (t.starttime == -1) t.starttime = t.timelinestarttime + " << i64_text(w.start_us) << ";\n"
      << "    if (t.fastforward) {\n"
      << "        t.overridetime = " << i64_text(w.length_us) << ";\n"
      << "        " << body << "(t);\n"
      << "        return 0;\n"
      << "    }\n"
      << "    if (t.nodestate == 0 && (g->aborting || t.spawntime > t.endtime)) {\n"
      << "        *t.timeline_result = 0;\n"
      << "        return 0;\n"
      << "    }\n"
      << "    const i64 r = *t.timeline_result;\n"
      << "    if ((r == 0 || r == -1) && g->gametime < t.starttime) return g->gametime >= t.endtime ? 0 : -1;\n"
      << "    if ((t.timeline_sentinel && *t.timeline_sentinel <= 0) || !(r == 0 || r == -1)) {\n"
      << "        t.endtime = g->gametime;\n"
      << "        if (g->gametime < t.starttime) return 0;\n"
      << "    }\n"
      << "    i64 ret = " << body << "(t);\n"
      << "    if (t.endtime > 0 && g->gametime < t.endtime) ret = -1;\n"
      << "    return ret;\n"
      << "}\n";
}

}  // namespace echo::script::detail
