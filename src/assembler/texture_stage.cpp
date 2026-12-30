// The texture stage: every `ResourceKind::Texture` in the Document becomes the pair of artifacts
// the engine loads. Sibling of the mesh stage and built the same way, for the same reason -- an
// authored texture that reaches the Document and stops there is a level that renders untextured.
//
// ★ IT BRANCHES ON CONTENT AND NOTHING ELSE. It reads `Document::resources`, emits one pair per
//   texture, and has no idea whether the Document was imported from a stock archive or read out of
//   a .glb. There is no origin to branch on because the Document carries none.
//
// ★ THE ARTIFACT IS NAMED AFTER ITSELF, so `writes_identity()` is false and this stage never
//   touches a LevelToken.
//
// ★★ ONE WRITER. The bytes come from `codecs::author_texture`, which is the body
//    `TextureReader::encode` forwards to -- so an authored texture and a decoded one are emitted by
//    identical code. This stage does not know how to serialise a texture and must not learn.

#include <echo/assembler/texture_stage.hpp>

#include <echo/assembler/package.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/foundation/primitives.hpp>

#include <string>
#include <variant>
#include <vector>

namespace echo {
namespace {

constexpr std::string_view kTextureType = "cgtextureresourceWin10";
// Derived, not copied: the codec header records the bucket as 0xBEAC1969CB7B8861 and states it is
// the type name with the engine's own "gpu" suffix. The oracle asserts the two agree, so a wrong
// literal cannot put the pixels in a bucket nothing reads.
constexpr std::string_view kTextureGpuType = "cgtextureresourceWin10gpu";

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return d;
}

class EmitTextureResources final : public AssemblerStage {
public:
    std::string_view name() const override { return "EmitTextureResources"; }
    std::span<const ResourceTypeHash> emits() const override { return emits_; }
    bool writes_identity() const override { return false; }

    void emit(AssembleCtx& ctx) const override {
        const model::Document& doc = ctx.doc();
        const std::optional<SpecId> spec =
            codecs::spec_id_of_name("SR-FMT-CGTEXTURERESOURCEWIN10");
        bool spec_reported = false;

        for (const model::Resource* res : model::resources_in_canonical_order(doc)) {
            if (res->kind != model::ResourceKind::Texture) continue;
            const auto* body = std::get_if<model::TextureBody>(&res->body);
            if (body == nullptr) {
                ctx.report(blocking("ASM.TEX.BODY",
                                    "a resource declared as a texture does not hold a TextureBody",
                                    std::to_string(static_cast<u64>(res->name))));
                continue;
            }

            Result<codecs::TextureResource> image = codecs::texture_resource_from_body(*body);
            for (const Diagnostic& d : image.diagnostics()) ctx.report(d);
            if (!image.has_value()) continue;

            std::vector<u8> resource_bytes;
            std::vector<u8> gpu_bytes;
            std::string error;
            if (!codecs::author_texture(image.value(), resource_bytes, gpu_bytes, error)) {
                ctx.report(blocking("ASM.TEX.AUTHOR",
                                    "the texture writer refused: " + error,
                                    std::to_string(static_cast<u64>(res->name))));
                continue;
            }

            if (!spec.has_value() && !spec_reported) {
                spec_reported = true;
                ctx.report(blocking(
                    "ASM.TEX.NO_SPEC",
                    "the spec registry has no row named SR-FMT-CGTEXTURERESOURCEWIN10, so texture "
                    "artifacts are emitted with no traceable layout. Adding the row is an "
                    "APPEND-ONLY change to src/spec-registry/layouts.cpp.",
                    std::string(kTextureType)));
            }
            const SpecId layout = spec.value_or(codecs::kNoSpec);
            ctx.pkg().add(emits_[0], res->name, layout, resource_bytes);
            ctx.pkg().add(emits_[1], res->name, layout, gpu_bytes);
        }
    }

private:
    ResourceTypeHash emits_[2] = {
        static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kTextureType))),
        static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kTextureGpuType))),
    };
};

}  // namespace

std::unique_ptr<AssemblerStage> make_texture_stage() {
    return std::make_unique<EmitTextureResources>();
}

}  // namespace echo
