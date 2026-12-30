#pragma once

// What survives a hung bake: a write-through log on disk (<app data>\bake.log), the
// pass that was running, every submission's GPU time, and DRED breadcrumbs after a device removal.
// Also the bake mode (Fast / Background) and the test-only fault injection. One bake thread at a time.

#include "slice_planner.hpp"

#include <string>

struct ID3D12Device;

namespace echo::render::bake {

void bake_log_open();                       // truncates; called when a bake starts
void bake_log(const char* format, ...);     // one timestamped line, on disk before it returns
void bake_log_close();

// The running pass, for the log and for the failure message. A new name closes the previous pass's
// submission summary.
void set_bake_pass(const std::string& name);
const std::string& bake_pass();

// The part of the whole lighting stage the next pass covers, so its progress never starts again at 0.
struct BakeShare { double from{0.0}, to{1.0}; };
void set_bake_share(BakeShare share);
BakeShare bake_share();

// Every bake submission's GPU time, from the queues' timestamps.
void record_submission(double gpu_ms, BakeMode planned);
struct SubmissionStats { u64 count{}, over_cap{}, over_ceiling{}; double max_ms{}; };
SubmissionStats submission_stats();         // since bake_log_open

// Fast while this process owns the foreground window and no full-screen app runs; Background otherwise.
// ECHO_BAKE_MODE=fast|background overrides. A failed GPU lock (GPU.LOCK.FAILED) forces Background.
// Cached for 250 ms.
BakeMode current_bake_mode();
const char* bake_mode_text(BakeMode);

// ECHO_BAKE_FAULT=hang:N makes the N-th submission (1-based) never signal its fence; removed:N removes
// the bake device at the N-th submission. Test seams for the bounded waits.
enum class BakeFault : u8 { None, Hang, Removed };
BakeFault take_submission_fault();
// ECHO_BAKE_MUTANT=unbounded_tiles plans every run_tiles pass with no time target and all samples per tile
// (bake_gi_tests' Ultra cap must-fail). Read once.
bool unbounded_tiles_mutant();

// The A4 sentence plus the pass and reason, and the DRED breadcrumbs in the log.
std::string gpu_failure_message(ID3D12Device* device, const char* what);

}  // namespace echo::render::bake
