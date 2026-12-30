#pragma once

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

// Where the tests find the game data that lives outside the repo. ECHO_CORPUS names the corpus itself
// (run_tests.ps1 sets it from -Corpus); ECHO_DATA_ROOT names the folder holding types/ and NameRecovery/.
// Without them the root is the build's ECHO_DATA_ROOT, the folder that holds the main checkout.
namespace echo::test {

inline std::string env_or_empty(const char* name) {
    char*       value = nullptr;
    std::size_t size = 0;
    std::string out;
    if (_dupenv_s(&value, &size, name) == 0 && value != nullptr) {
        out = value;
        std::free(value);
    }
    return out;
}

inline std::filesystem::path data_root() {
    const std::string env = env_or_empty("ECHO_DATA_ROOT");
    return env.empty() ? std::filesystem::path(ECHO_DATA_ROOT) : std::filesystem::path(env);
}

inline std::filesystem::path corpus_dir() {
    const std::string env = env_or_empty("ECHO_CORPUS");
    if (!env.empty()) return env;
    return data_root() / "types" / "echovr_clean_extract" / "48037dc70b0ecab2";
}

// A second extract that a few tests read beside the main one.
inline std::filesystem::path corpus2_dir() {
    return data_root() / "types" / "echovr_clean_extract" / "2b47aab238f60515";
}

inline std::filesystem::path names_ledger() { return data_root() / "NameRecovery" / "names.json"; }

// A missing corpus folder otherwise throws out of directory_iterator and ends the run with no message.
inline bool corpus_present(const std::filesystem::path& corpus, const char* suite) {
    std::error_code ec;
    if (std::filesystem::is_directory(corpus / "CGSceneResourceWin10", ec)) return true;
    std::printf("REFUSED  %s: there is no extracted corpus at %s (no CGSceneResourceWin10 folder there). "
                "Point the suite at a corpus folder that exists on this machine.\n",
                suite, corpus.string().c_str());
    return false;
}

}  // namespace echo::test
