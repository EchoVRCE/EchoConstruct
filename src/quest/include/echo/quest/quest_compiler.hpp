#pragma once
// QSH C4: the PS compiler seam (FXC ps_5_1 in-process) and the C5 driver-lock guard the compile path checks.

#include <echo_contracts.hpp>

#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace echo::quest {

// D3DCOMPILE_PACK_MATRIX_ROW_MAJOR | D3DCOMPILE_OPTIMIZATION_LEVEL1 (O1 is 0), frozen.
inline constexpr u32 kQuestFxcFlags = 1u << 3;

inline constexpr u8 kSvcScalar = 0, kSvcVector = 1, kSvcMatrixRows = 2, kSvcMatrixColumns = 3;   // D3D_SHADER_VARIABLE_CLASS

struct CompiledVar { std::vector<u32> index_chain; std::string name; u32 offset, size; u8 svc_class; u8 rows, cols; u32 elements; };
struct CompiledCBuffer { std::string name; u32 bind_point, space, size; std::vector<CompiledVar> vars; };   // vars: leaves, depth-first
struct CompiledBinding { std::string name; u8 sit_type; u8 srv_dim; u32 bind_point, space, count; };       // D3D_SHADER_INPUT_TYPE / D3D_SRV_DIMENSION
struct CompiledReflection { std::vector<CompiledCBuffer> cbuffers; std::vector<CompiledBinding> bindings; u32 input_params; u32 output_params; };

struct IQuestCompiler {
    virtual ~IQuestCompiler() = default;
    virtual std::string_view identity() const = 0;                                                    // module file version + profile + flags
    virtual Result<std::vector<u8>> compile_ps(std::string_view hlsl, std::string_view entry) = 0;    // QSH.COMPILE.FAIL: first 4 error lines
    virtual Result<CompiledReflection> reflect(std::span<const u8> dxbc) = 0;
    virtual void warm() {}                                                                            // the queue's first call: loads a cold DLL
};

// d3dcompiler_47 from System32, pinned for the process. Absent -> QSH.COMPILER.ABSENT.
Result<std::unique_ptr<IQuestCompiler>> load_fxc_compiler();

// ── C5 guard. "No queue worker and no done callback ever takes the GPU driver lock, and nothing heavy runs while the
//    driver lock is held." The held flag is foundation's HeldLockMark, which FrameDriverLock sets around a frame.
enum class ThreadRole : u8 { Other, Frame, QuestWorker };
void       set_thread_role(ThreadRole) noexcept;
ThreadRole thread_role() noexcept;
bool       this_thread_holds_driver_lock() noexcept;

// On in Debug builds and in test binaries (ECHO_LOCK_GUARD=1 in the environment, or set here); off otherwise.
void set_lock_guard(bool on) noexcept;
bool lock_guard_on() noexcept;

struct LockGuardViolation : std::logic_error { using std::logic_error::logic_error; };

// Heavy entry points: throws LockGuardViolation when the guard is on and this thread holds the driver lock.
void require_no_driver_lock(const char* where);
// render::driver_mutex() calls this before any taker blocks (foundation's before_driver_lock, installed by
// set_thread_role): throws on a QuestWorker thread when the guard is on.
void check_driver_lock_acquire(const char* where);

Diagnostic driver_lock_refusal(const std::string& what);   // QSH.THREAD.DRIVER_LOCK

}  // namespace echo::quest
