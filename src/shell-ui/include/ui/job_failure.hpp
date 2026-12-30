#pragma once

#include <exception>
#include <filesystem>
#include <new>
#include <string>
#include <string_view>
#include <system_error>

#include <echo_contracts.hpp>

namespace echo::ui {

// Call only from inside a catch block: names the exception in flight as the failure of `job`
// ("The bake", "The probe fit"), so a background job refuses with a sentence instead of terminating the editor.
inline Diagnostic job_failure(std::string_view job, std::string code) {
    std::string why;
    std::string next = "Try again; if it keeps failing, restart the editor.";
    try {
        throw;
    } catch (const std::bad_alloc&) {
        why = "the editor ran out of memory";
        next = "Close other programs or choose a lower bake quality, then try again.";
    } catch (const std::filesystem::filesystem_error& e) {
        const std::u8string path = e.path1().u8string();
        why = "a file could not be used (" + std::string(path.begin(), path.end()) + ": " + e.code().message() + ")";
        next = "Check that the disk has free space and the folder is writable, then try again.";
    } catch (const std::system_error& e) {
        why = e.code().message();
    } catch (const std::exception& e) {
        why = *e.what() ? e.what() : "an internal error";
    } catch (...) {
        why = "an internal error";
    }
    return {Severity::Blocking, std::move(code), std::string(job) + " stopped: " + why + ". Your map is unchanged. " + next, {}, {}};
}

}  // namespace echo::ui
