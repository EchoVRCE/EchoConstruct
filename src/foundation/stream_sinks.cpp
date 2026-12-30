#include <echo/foundation/stream_sinks.hpp>

#include <echo/foundation/primitives.hpp>

#include <fstream>
#include <streambuf>
#include <system_error>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace echo::foundation {

namespace {

Status refused(std::string code, std::string message, const std::filesystem::path& file) {
    Status s;
    s.add({Severity::Blocking, std::move(code), std::move(message), path_utf8(file), {}});
    return s;
}

// Unbuffered: every write reaches xsputn at once, so no flush is ever needed before reading the result.
class AppendBuffer : public std::streambuf {
public:
    std::string bytes;

protected:
    int_type overflow(int_type ch) override {
        if (!traits_type::eq_int_type(ch, traits_type::eof())) bytes.push_back(traits_type::to_char_type(ch));
        return traits_type::not_eof(ch);
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        bytes.append(s, static_cast<std::size_t>(n));
        return n;
    }
};

class CompareBuffer : public std::streambuf {
public:
    explicit CompareBuffer(std::string_view expected) : expected_(expected) {}
    bool same() const noexcept { return same_ && at_ == expected_.size(); }

protected:
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
        const char c = traits_type::to_char_type(ch);
        xsputn(&c, 1);
        return ch;
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        const std::string_view written(s, static_cast<std::size_t>(n));
        if (same_) same_ = at_ + written.size() <= expected_.size() && std::string_view(expected_).substr(at_, written.size()) == written;
        at_ += written.size();
        return n;
    }

private:
    std::string expected_;
    std::size_t at_   = 0;
    bool        same_ = true;
};

}  // namespace

struct AtomicTextFile::State {
    std::filesystem::path target, temp;
    std::ofstream         file;
    bool                  committed = false;
};

AtomicTextFile::AtomicTextFile(std::filesystem::path target) : state_(std::make_unique<State>()) {
    state_->temp = target;
    state_->temp += ".tmp";
    state_->target = std::move(target);
    state_->file.open(state_->temp, std::ios::binary | std::ios::trunc);
}

AtomicTextFile::~AtomicTextFile() {
    if (state_->committed) return;
    state_->file.close();
    std::error_code ignored;
    std::filesystem::remove(state_->temp, ignored);
}

std::ostream& AtomicTextFile::out() { return state_->file; }

Status AtomicTextFile::commit() {
    State& s = *state_;
    if (s.committed) return {};
    if (!s.file.is_open()) return refused("FILE.ATOMIC.OPEN", "could not create " + path_utf8(s.temp) + " to write it.", s.target);
    s.file.flush();
    const bool written = s.file.good();
    s.file.close();
    if (!written || s.file.fail()) {
        std::error_code ignored;
        std::filesystem::remove(s.temp, ignored);
        return refused("FILE.ATOMIC.WRITE", "could not write " + path_utf8(s.temp) + "; the disk may be full.", s.target);
    }
    if (!MoveFileExW(s.temp.c_str(), s.target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const std::string why = std::system_category().message(static_cast<int>(GetLastError()));
        std::error_code   ignored;
        std::filesystem::remove(s.temp, ignored);
        return refused("FILE.ATOMIC.REPLACE", "could not replace " + path_utf8(s.target) + " (" + why + ").", s.target);
    }
    s.committed = true;
    return {};
}

struct HashInput::State {
    explicit State(Fn h) : hash(h) {}
    Fn           hash;
    AppendBuffer buffer;
};

HashInput::HashInput(Fn hash) : std::ostream(nullptr), state_(std::make_unique<State>(hash)) { rdbuf(&state_->buffer); }

HashInput::~HashInput() = default;

u64 HashInput::finish() {
    const std::string& bytes = state_->buffer.bytes;
    return state_->hash(std::span(reinterpret_cast<const u8*>(bytes.data()), bytes.size()));
}

struct SameBytes::State {
    explicit State(std::string_view expected) : buffer(expected) {}
    CompareBuffer buffer;
};

SameBytes::SameBytes(std::string_view expected) : std::ostream(nullptr), state_(std::make_unique<State>(expected)) {
    rdbuf(&state_->buffer);
}

SameBytes::~SameBytes() = default;

bool SameBytes::same() const { return !fail() && state_->buffer.same(); }

namespace {

// CommandLineToArgvW's rules: backslashes double only before a quote, and an argument with a space, a tab or a
// quote (or none at all) is quoted.
void append_argument(std::wstring& line, std::wstring_view arg) {
    if (!line.empty()) line.push_back(L' ');
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring_view::npos) {
        line.append(arg);
        return;
    }
    line.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        line.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        backslashes = 0;
        line.push_back(c);
    }
    line.append(backslashes * 2, L'\\');
    line.push_back(L'"');
}

}  // namespace

void CommandLine::add(std::wstring_view arg) { append_argument(line_, arg); }

void CommandLine::add(const std::filesystem::path& p) { append_argument(line_, p.native()); }

wchar_t* CommandLine::for_create_process() { return line_.data(); }

}  // namespace echo::foundation
