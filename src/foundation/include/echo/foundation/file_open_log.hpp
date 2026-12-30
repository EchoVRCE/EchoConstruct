#pragma once

#include <filesystem>

namespace echo::file_open_log {

// Appends each distinct file the process opens through CreateFileW to `log`, one absolute path per line,
// by redirecting the CreateFileW import of every module loaded so far (the exe and the CRT). Opens made
// by modules loaded later are not seen. Exists so tools/scratch_corpus.py can copy exactly what a run
// read. Returns false if the log cannot be created; call at most once, before other threads start.
bool start(const std::filesystem::path& log);

// start(%ECHO_FILE_OPEN_LOG%) when the variable is set.
void start_from_environment();

}  // namespace echo::file_open_log
