#pragma once
// Typed sinks that replace every string-stream use (FW-HEXFIX section 1.1). Each one lets bytes in and lets only its
// typed result out: a committed file, a hash, a bool, or a CreateProcessW command line.

#include <filesystem>
#include <memory>
#include <ostream>
#include <span>
#include <string>
#include <string_view>

#include <echo/foundation/hex_key.hpp>

#include <echo_contracts.hpp>

namespace echo::foundation {

class AtomicTextFile {   // <target>.tmp then MoveFileExW(REPLACE_EXISTING) on commit(); the bytes are never readable back
public:
    explicit AtomicTextFile(std::filesystem::path target);
    ~AtomicTextFile();   // an uncommitted .tmp is removed
    AtomicTextFile(const AtomicTextFile&) = delete;
    AtomicTextFile& operator=(const AtomicTextFile&) = delete;
    std::ostream& out();
    Status commit();

private:
    struct State;
    std::unique_ptr<State> state_;
};

class HashInput : public std::ostream {   // bytes fed to a hash; only the hash comes out (byte-identical to hashing the old string)
public:
    using Fn = u64 (*)(std::span<const u8>);
    explicit HashInput(Fn hash);
    ~HashInput() override;
    u64 finish();

private:
    struct State;
    std::unique_ptr<State> state_;
};

class SameBytes : public std::ostream {   // compares written bytes with `expected`; only a bool comes out (selftests)
public:
    explicit SameBytes(std::string_view expected);
    ~SameBytes() override;
    bool same() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

class CommandLine {   // child-process command line; its text reaches CreateProcessW only (rule E7)
public:
    void add(std::wstring_view arg);
    void add(const HexKey& key);
    void add(const std::filesystem::path& p);
    // A wide literal or std::wstring converts to both wstring_view and path, so these pick the argument form.
    void add(const wchar_t* arg) { add(std::wstring_view(arg)); }
    void add(const std::wstring& arg) { add(std::wstring_view(arg)); }
    // A narrow string would reach the path form through the ANSI code page.
    void add(const char*) = delete;
    void add(std::string_view) = delete;
    wchar_t* for_create_process();

private:
    std::wstring line_;
};

}  // namespace echo::foundation
