#pragma once
// MCP_DESIGN 14: the agent docs. Hand-written pages (docs/agent/*.md, embedded at build time) plus pages generated
// from the op, create-source and read-kind registries, served by ec_docs, the `docs` read, MCP resources and
// prompts, and written out as a skill folder. The instructions' cheat sheet is generated from the same registries.

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/mcp/tool.hpp>

namespace echo::agent {

struct DocPage {
    std::string name, text;
};

// The hand-written pages as embedded, line endings normalised to LF, sorted by name.
std::span<const DocPage> handwritten_pages();
// The user guide (docs/creator/*.md), embedded the same way: MCP resources only, outside the topics and budgets.
std::span<const DocPage> guide_pages();

// A deliberately conservative token estimate (about 3.5 bytes per token for prose mixed with JSON), used by every
// budget in MCP_DESIGN 14.4.
std::size_t budget_tokens(std::string_view text);

// A registry signature as the cheat sheet prints it: no space after a comma.
std::string sheet_signature(std::string_view signature);

class Docs {
public:
    explicit Docs(std::vector<DocPage> handwritten);

    std::string core, cheat_sheet, instructions;   // instructions = core + conventions line + cheat sheet
    std::string hash;                              // docs_hash: changes when any page or the instructions change
    std::map<std::string, std::string, std::less<>> topics;   // hand-written by name, generated as ops/<op>, reads/<kind>
    std::vector<std::string> handwritten_names;

    mcp::ToolResult                  call(std::string_view args_json) const;   // ec_docs
    std::optional<std::string>       profile(std::string_view name) const;
    std::optional<mcp::ContentBlock> resource(std::string_view uri) const;
    std::optional<std::string>       prompt(std::string_view name, std::string_view args_json) const;   // a prompts/get result
    std::string                      resources_json() const;            // resources/list entries
    std::string                      resource_templates_json() const;   // resources/templates/list entries
    std::string                      prompts_json() const;              // prompts/list entries
    // SKILL.md (stamped with editor_version and docs_hash) plus references/*.md into `folder`; an error message on failure.
    std::optional<std::string> export_skill(const std::filesystem::path& folder, std::string_view editor_version) const;
};

// Built once, on first use, from the embedded pages and the registries (call it after static registration).
const Docs& docs();
// Settings > Agents > Export skill: the folder the user picked, or its echoconstruct subfolder when it is a skills root.
std::filesystem::path skill_folder_in(const std::filesystem::path& chosen);
inline bool g_mutant_skill_folder_flat = false;   // Export skill writes straight into the picked folder

inline constexpr std::string_view kDocsUriPrefix = "ec:" "//docs/";   // split for privacy_check: not a web host
inline constexpr std::string_view kOpsUriPrefix  = "ec:" "//ops/";
inline constexpr std::string_view kGuideUriPrefix = "ec:" "//guide/";

}  // namespace echo::agent
