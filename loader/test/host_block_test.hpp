#pragma once

// D2c P2b: in-game notices and block_and_exit (group 11). The notice queue and the texts in-process;
// the helper threads, the loader-lock refusals and the exit code in child processes of this exe.

#include <string>

struct BlockTally {
    int checks = 0;
    int failures = 0;
};

BlockTally test_d2c_notice_block(const std::wstring& scratch_dir);

// --child-block / --child-notice / --child-lockprobe: the child side of the tests above.
bool is_notice_child(const wchar_t* mode);
int  run_notice_child(int argc, wchar_t** argv);
