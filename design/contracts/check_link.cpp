// Wave-0 exit oracle, part 2: one stub definition per declared free function / out-of-line member,
// then LINK. This proves the contract set is implementable and closed — not merely parseable.
#include "echo_contracts.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

namespace echo {

Symbol64 rad_hash(std::string_view) noexcept { return Symbol64{0}; }
bool signed64_less(u64 a, u64 b) noexcept { return static_cast<i64>(a) < static_cast<i64>(b); }

namespace registry {
static TypeSchema g_schema;
const TypeSchema& schema(CsNameHash) { return g_schema; }
SpecState state(SpecId) noexcept { return SpecState::UnverifiedClaim; }
} // namespace registry

namespace model {
bool field_equal(const Document&, const Document&) noexcept { return true; }

Result<FieldRef> FieldAccess::resolve(CsNameHash, std::string_view) { return {}; }
const FieldValue* FieldAccess::read(const ComponentInstance&, FieldRef) noexcept { return nullptr; }

ActorId    DocumentEditor::create_actor(ActorNameHash) { return ActorId{0}; }
void       DocumentEditor::remove_actor(ActorId) {}
void       DocumentEditor::set_actor_name(ActorId, std::string_view) {}
void       DocumentEditor::set_actor_transform(ActorId, const Trs&) {}
void       DocumentEditor::set_actor_parent(ActorId, std::optional<ActorId>) {}
void       DocumentEditor::set_actor_visible(ActorId, bool) {}
void       DocumentEditor::create_component(ActorId, CsNameHash, Symbol64) {}
void       DocumentEditor::remove_component(ActorId, CsNameHash, Symbol64) {}
void       DocumentEditor::rename_component(ActorId, Symbol64, Symbol64) {}
void       DocumentEditor::set_level_name(std::string_view) {}
void       DocumentEditor::set_field(ActorId, CsNameHash, Symbol64, FieldId, FieldValue) {}
ResourceId DocumentEditor::create_resource(ResourceKind, ResourceNameHash) { return ResourceId{0}; }
void       DocumentEditor::remove_resource(ResourceId) {}
void       DocumentEditor::set_resource_body(ResourceId, ModelFragment) {}
void       DocumentEditor::set_gamemode(GamemodeConfig) {}
void       DocumentEditor::set_level_facts(LevelFacts) {}
void       DocumentEditor::set_actor_scene_rows(ActorId, std::vector<ScenePropRow>) {}
void       DocumentEditor::set_actor_scene_node(ActorId, std::optional<SceneNode>) {}
void       DocumentEditor::set_export_name(std::string) {}
void       DocumentEditor::set_script_const_edit(ScriptConstEdit) {}
void       DocumentEditor::clear_script_const_edit(u64, std::string_view, std::string_view) {}
void       DocumentEditor::set_stock_graph_edits(u64, std::vector<StockGraphEdit>) {}
void       DocumentEditor::set_parent_token(LevelToken) {}
const Actor*    DocumentEditor::actor(ActorId) const noexcept { return nullptr; }
const Resource* DocumentEditor::resource(ResourceId) const noexcept { return nullptr; }
std::size_t     DocumentEditor::actor_count() const noexcept { return 0; }
std::size_t     DocumentEditor::resource_count() const noexcept { return 0; }
const LevelFacts& DocumentEditor::level_facts() const noexcept { static const LevelFacts f; return f; }
} // namespace model

std::shared_ptr<const DerivedFragment> BakeStore::get(model::BakeKey) const { return nullptr; }
void BakeStore::put(model::BakeKey, DerivedFragment) {}
void BakeStore::clear() {}

u64 Package::content_hash() const noexcept { return 0; }
std::span<const Package::IndexEntry> Package::index() const& noexcept { return index_; }
std::span<const u8> Package::bytes() const& noexcept { return bytes_; }

void PackageBuilder::add(ResourceTypeHash, ResourceNameHash, SpecId, std::span<const u8>) {}
void PackageBuilder::write_identity(ResourceTypeHash, ResourceNameHash, u32, const model::LevelToken&) {}
void PackageBuilder::declare_identity_range(ResourceTypeHash, ResourceNameHash, u32, u32) {}
std::size_t PackageBuilder::artifact_count() const noexcept { return 0; }

model::LevelToken IdentityFactory::mint(std::string_view) { return model::LevelToken{}; }

static model::Document      g_doc;
static PackageBuilder*      g_pkg = nullptr;
const model::Document& AssembleCtx::doc() const noexcept { return g_doc; }
std::shared_ptr<const DerivedFragment> AssembleCtx::baked(const BakeStage&, BakeUnit) { return nullptr; }
PackageBuilder& AssembleCtx::pkg() noexcept { return *g_pkg; }
void AssembleCtx::report(Diagnostic) {}

Result<Package> assemble(const model::Document&) { return {}; }
Status write_package(const Package&, const std::filesystem::path&) { return {}; }
Status build_and_play(const model::Document&, const PlayOptions&) { return {}; }

std::optional<Capture> CaptureStore::get(CaptureId) const { return std::nullopt; }
Result<std::vector<u8>> CaptureStore::derive_artifact(CaptureId, ArtifactKind) const { return {}; }

namespace persist {
Status save(const model::Document&, const ProjectSettings&, std::span<const JournaledCommand>,
            const std::filesystem::path&) { return {}; }
Result<RawProject>    read_raw(const std::filesystem::path&) { return {}; }
Result<LoadedProject> migrate_and_parse(RawProject) { return {}; }
Result<LoadedProject> load(const std::filesystem::path&) { return {}; }
} // namespace persist

namespace dist {
Status install_package(const Package&, const std::filesystem::path&) { return {}; }
Status launch_by_hash(ResourceNameHash, const PlayOptions&) { return {}; }
} // namespace dist

namespace foundation {
void fill_diagnostic_names(std::span<Diagnostic>) {}
void fill_names(Status&) {}
} // namespace foundation

void ServiceLocator::provide(std::shared_ptr<Service>) {}
std::shared_ptr<Service> ServiceLocator::get(std::string_view) const { return nullptr; }

} // namespace echo

// FWR-160: freed blocks are scribbled, so a loop that reads a destroyed temporary sees garbage every
// time rather than whatever the heap happened to leave behind.
namespace {
constexpr std::size_t kSizePrefix = 16;   // keeps operator new's 16-byte alignment
}
void* operator new(std::size_t size) {
    auto* block = static_cast<unsigned char*>(std::malloc(size + kSizePrefix));
    if (!block) throw std::bad_alloc{};
    std::memcpy(block, &size, sizeof size);
    return block + kSizePrefix;
}
void operator delete(void* p) noexcept {
    if (!p) return;
    auto* block = static_cast<unsigned char*>(p) - kSizePrefix;
    std::size_t size = 0;
    std::memcpy(&size, block, sizeof size);
    std::memset(p, 0xDD, size);
    std::free(block);
}
void operator delete(void* p, std::size_t) noexcept { operator delete(p); }

namespace {
const std::string kKeptCode = "CONTRACT.TEMPORARY.DIAGNOSTIC.KEPT";   // longer than any small-string buffer

echo::Diagnostic kept_warning() {
    echo::Diagnostic d;
    d.severity = echo::Severity::Warning;
    d.code = kKeptCode;
    d.message = "Read after the loop header: the temporary must hand its diagnostics over";
    return d;
}
echo::Status warned_status() {
    echo::Status s;
    s.add(kept_warning());
    return s;
}
echo::Result<std::vector<std::string>> warned_result() {
    echo::Result<std::vector<std::string>> r(std::vector<std::string>{kKeptCode});
    r.add(kept_warning());
    return r;
}
bool is_kept(const std::string& code) { return code.size() == kKeptCode.size() && code == kKeptCode; }

// A range-for over a temporary's accessor: on the span-only contract each body read freed memory.
bool temporaries_stay_alive() {
    int kept = 0;
    for (const echo::Diagnostic& d : warned_status().diagnostics()) kept += is_kept(d.code);
    for (const echo::Diagnostic& d : warned_result().diagnostics()) kept += is_kept(d.code);
    for (const std::string& code : warned_result().value()) kept += is_kept(code);
    if (kept != 3) std::printf("FAIL temporary diagnostics: %d of 3 codes intact\n", kept);
    return kept == 3;
}

// FWR-161: taking a failed Status's or Result's diagnostics through std::move must not turn it into a success.
bool moved_blocking_stays_failed() {
    echo::Diagnostic blocking = kept_warning();
    blocking.severity = echo::Severity::Blocking;
    echo::Status status;
    status.add(blocking);
    echo::Result<int> result(7);
    result.add(blocking);
    const std::vector<echo::Diagnostic> from_status = std::move(status).diagnostics();
    const std::vector<echo::Diagnostic> from_result = std::move(result).diagnostics();
    const bool failed = !status.ok() && !result.ok() && from_status.size() == 1 && from_result.size() == 1;
    if (!failed)
        std::printf("FAIL moved-from blocking: status ok()=%d result ok()=%d\n", int(status.ok()), int(result.ok()));
    return failed;
}
}  // namespace

int contracts_smoke();

int main() {
    if (!temporaries_stay_alive()) return 1;
    if (!moved_blocking_stays_failed()) return 1;
    return contracts_smoke() == 0 ? 1 : 0;   // non-zero doc content => success
}
