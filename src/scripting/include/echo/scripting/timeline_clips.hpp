#pragma once
// Timeline clips read from the machine code. A SPAWN_WAIT that plays a timeline starts one thread per
// clip at `execute_timeline_<id>`: the clip waits for its window [start, start + length] measured from
// the thread's timelinestarttime, and while it is open runs `execute_timeline_<id>_node`, an ordinary
// node Execute whose animated inputs come from keyframe curves sampled at the clip's frame.
#include <echo/scripting/graph.hpp>
#include <echo/scripting/script_module.hpp>

#include <optional>

#include <string>
#include <utility>
#include <vector>

namespace echo::script {

// The keyframe sampler every clip body calls, one copy per DLL.
inline constexpr std::string_view kCurveSamplerSymbol = "?SampleBezierCurveClamped@NRadMath@@YAMPEBMHMMM@Z";
// The data lift names each sampler call's result `curve:<call rva hex>`, the source of the input it feeds.
inline constexpr std::string_view kCurveSourcePrefix = "curve:";

// One key of a curve, as the curve data holds it: six floats. Sampling between two keys is the cubic
// Bezier over values (value, out_value of the left key, in_value of the right key, value); the handle
// frames are stored but not read by the sampler.
struct TimelineKey {
    float frame{}, value{}, in_frame{}, in_value{}, out_frame{}, out_value{};
};

struct TimelineCurve {
    u32                      call{};      // the sampler call, which names the curve's data source
    u32                      rdata{};     // where the keys live in the DLL
    float                    lo{}, hi{};  // the frame is clamped to [lo, hi] before sampling
    std::vector<TimelineKey> keys;
};

struct TimelineClip {
    u64                        id{};          // the clip's node id, from execute_timeline_<id>
    std::string                proc, node_proc;
    i64                        start_us{}, end_us{};   // the window, from timelinestarttime
    i64                        length_us{};            // the overridetime a fast-forward sets
    float                      frames_per_second{};   // 0 when the node samples no curve
    std::vector<TimelineCurve> curves;                // in the order the node body samples them
};

struct TimelineLift {
    std::vector<TimelineClip>                        clips;
    std::vector<std::pair<std::string, std::string>> refused;   // proc, reason
};

TimelineLift lift_timeline_clips(const ScriptModule&);

// A clip travels on its node in the lifted graph: the window as these port values (microseconds as
// i64 bits, the frame rate as float bits), and each curve as the expression root of the input it
// animates, its body curve_body().
inline constexpr std::string_view kClipStartPort  = "clip.start_us";
inline constexpr std::string_view kClipEndPort    = "clip.end_us";
inline constexpr std::string_view kClipLengthPort = "clip.length_us";
inline constexpr std::string_view kClipFpsPort    = "clip.fps";

// `curve:<lo>,<hi>;<frame>,<value>,<in_frame>,<in_value>,<out_frame>,<out_value>;...`, every float as
// its bits in hex: self-contained, so lowering and codegen need no DLL.
std::string                  curve_body(const TimelineCurve&);
// nullopt for anything else, including the data lift's `curve:<call>` source and a curve with no key.
std::optional<TimelineCurve> parse_curve_body(std::string_view body);

// Writes every clip onto its node of the lifted graph. A clip that was refused, has no node, or has a
// curve that does not feed exactly one of its node's inputs is left as the data lift has it (its
// samples stay `curve:<call>` roots, which the importer carries Raw) and named in the result.
std::vector<std::string> carry_timeline_clips(ScriptGraph&, const TimelineLift&);

// Every clip as one tab-separated line: id, start, end, length, fps and each curve's clamp and keys.
std::vector<std::string> timeline_clip_rows(const TimelineLift&);

}  // namespace echo::script
