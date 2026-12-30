// Wave-0 exit oracle, part 1: prove the contract types are COMPLETE and instantiable.
// This is what C-1 failed: a std::variant over incomplete alternatives, Result<void>, and a
// Document containing undefined types by value. Compiling this TU is the falsifiable test.
#include "echo_contracts.hpp"

#include <type_traits>
#include <utility>

using namespace echo;

// 1. Document is constructible and holds every alternative by value.
static model::Document make_doc() {
    model::Document d;
    // A 4-hop parent chain: gauss_section02 -> gauss -> war_room -> glb_mp -> root.
    // Identity is now an OPAQUE TOKEN minted in `persistence`. The assembler never sees a name.
    // This TU is not in the export path, so it may legally mint one (and this line is itself the
    // proof that the mint is the only route: there is no other way to obtain a non-null token).
    d.identity.self   = IdentityFactory::mint("mpl_combat_gauss_section02");
    d.identity.parent = IdentityFactory::mint("mpl_combat_gauss");
    (void)d.identity.self.is_null();
    (void)(d.identity.self == d.identity.parent);

    model::Actor a;
    a.name = "game_frisbee";
    a.components.push_back(model::ComponentInstance{});
    d.actors.push_back(std::move(a));

    // every ModelFragment alternative must be complete for the variant to instantiate
    d.resources.push_back(model::Resource{ResourceId{1}, model::ResourceKind::Mesh,
                                          ResourceNameHash{2}, model::MeshBody{}});
    d.resources.push_back(model::Resource{ResourceId{2}, model::ResourceKind::Material,
                                          ResourceNameHash{3}, model::MaterialBody{}});
    d.resources.push_back(model::Resource{ResourceId{3}, model::ResourceKind::ShaderSet,
                                          ResourceNameHash{4}, model::ShaderSetBody{}});
    d.resources.push_back(model::Resource{ResourceId{4}, model::ResourceKind::NavIntent,
                                          ResourceNameHash{5}, model::NavIntentBody{}});
    d.resources.push_back(model::Resource{ResourceId{5}, model::ResourceKind::ScriptGraph,
                                          ResourceNameHash{6},
                                          std::make_shared<model::ScriptGraphBody>()});
    d.resources.push_back(model::Resource{ResourceId{6}, model::ResourceKind::Opaque,
                                          ResourceNameHash{7}, model::OpaqueBody{}});

    d.gamemode.arena  = model::ArenaConfig{};
    d.gamemode.combat = model::CombatConfig{model::CombatConfig::Mode::Payload};
    d.gamemode.ai     = model::AiConfig{true, ResourceId{4}};
    return d;
}

// 2. Result<T> and Status instantiate (Result<void> was ill-formed and is replaced by Status).
static Status status_path()          { return Status{}; }
static Result<Package> result_path() { return Result<Package>{}; }
static Result<model::ModelFragment> frag_path() { return Result<model::ModelFragment>{}; }

// 2b. FWR-160: an lvalue lends a view; a temporary hands over an owning value, so a range-for over
//     `f().diagnostics()` or `f().value()` keeps what it iterates alive. Red on the span-only header.
static_assert(std::is_same_v<decltype(std::declval<Status&>().diagnostics()), std::span<const Diagnostic>>);
static_assert(std::is_same_v<decltype(std::declval<const Status&>().diagnostics()), std::span<const Diagnostic>>);
static_assert(std::is_same_v<decltype(std::declval<Status>().diagnostics()), std::vector<Diagnostic>>);
static_assert(std::is_same_v<decltype(std::declval<const Status>().diagnostics()), std::vector<Diagnostic>>);
static_assert(std::is_same_v<decltype(std::declval<Result<Package>&>().diagnostics()), std::span<const Diagnostic>>);
static_assert(std::is_same_v<decltype(std::declval<Result<Package>>().diagnostics()), std::vector<Diagnostic>>);
static_assert(std::is_same_v<decltype(std::declval<const Result<Package>>().diagnostics()), std::vector<Diagnostic>>);
static_assert(std::is_same_v<decltype(std::declval<Result<Package>&>().value()), Package&>);
static_assert(std::is_same_v<decltype(std::declval<const Result<Package>&>().value()), const Package&>);
static_assert(std::is_same_v<decltype(std::declval<Result<Package>>().value()), Package>);
template <class R> concept value_callable = requires(R&& r) { static_cast<R&&>(r).value(); };
static_assert(value_callable<Result<Package>> && value_callable<Result<Package>&>);
static_assert(!value_callable<const Result<Package>>);

// FWR-161: the views into a Package or SharedBytes are lvalue-only; on a temporary they do not compile.
template <class P> concept index_callable = requires(P&& p) { static_cast<P&&>(p).index(); };
template <class P> concept package_bytes_callable = requires(P&& p) { static_cast<P&&>(p).bytes(); };
template <class B> concept shared_view_callable = requires(B&& b) { static_cast<B&&>(b).begin(); };
template <class B> concept shared_bytes_callable = requires(B&& b) { static_cast<B&&>(b).bytes(); };
static_assert(index_callable<const Package&> && !index_callable<Package> && !index_callable<const Package>);
static_assert(package_bytes_callable<const Package&> && !package_bytes_callable<Package>);
static_assert(shared_view_callable<const persist::SharedBytes&> && !shared_view_callable<persist::SharedBytes>);
static_assert(shared_bytes_callable<const persist::SharedBytes&> && !shared_bytes_callable<persist::SharedBytes>);
static_assert(std::is_convertible_v<const persist::SharedBytes&, const std::vector<u8>&>
              && !std::is_convertible_v<persist::SharedBytes, const std::vector<u8>&>);

// 3. Every DerivedFragment alternative is complete.
static DerivedFragment derived_path() { return DerivedFragment{GiAtlas{}}; }

// 4. The polymorphic interfaces are implementable (a stub per abstract contract).
namespace {
struct StubCodec final : Codec {
    ResourceTypeHash type() const override { return ResourceTypeHash{0}; }
    SpecId layout_spec() const override { return SpecId{0}; }
    Result<model::ModelFragment> decode(std::span<const u8>) const override { return {}; }
    Result<std::vector<u8>> author(const model::ModelFragment&) const override { return {}; }
};
struct StubStage final : AssemblerStage {
    std::string_view name() const override { return "stub"; }
    std::span<const ResourceTypeHash> emits() const override { return {}; }
    bool writes_identity() const override { return false; }
    void emit(AssembleCtx&) const override {}
};
struct StubBake final : BakeStage {
    SpecId baker_version() const override { return SpecId{0}; }
    std::span<const SpecId> output_specs() const override { return {}; }
    BakeInputs declare_inputs(const model::Document&) const override { return {}; }
    std::vector<BakeUnit> units(const BakeInputs&) const override { return {}; }
    Result<DerivedFragment> bake(const BakeInputs&, BakeUnit) const override { return {}; }
    bool declared_by(const model::Document&) const override { return false; }
    // ★ FB-4. A baker that cannot answer all four does not compile, which is the point: the engine
    //   ships no bake staleness assert, so a geometrically wrong bake fails SILENTLY and our own
    //   oracles are the only protection. `bake-oracle-admissible` was normative with nothing to
    //   read until this member existed.
    BakeStage::OracleDecl oracle_decl() const override { return {}; }
};
// ★ The verification contract. A ladder that cannot answer `admit()` does not compile, which is
//   the point: launches are rare, and a probe with no offline falsification record must be refused
//   BEFORE the launch is spent rather than explained afterwards.
struct StubLadder final : verify::LaunchLadder {
    std::span<const verify::Rung> rungs() const override { return {}; }
    Status admit() const override { return {}; }
    Result<verify::LaunchRecord> run() const override { return {}; }
};

struct StubCmd final : model::Command {
    void apply(model::DocumentEditor&) override {}
    void revert(model::DocumentEditor&) override {}
    std::string label() const override { return "stub"; }
    CommandId coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return 0; }
};
struct StubBackend final : script::ScriptBackend {
    std::string_view name() const override { return "codegen"; }
    bool available(std::string*) const override { return true; }
    Result<script::Dll> emit(const script::GraphIR&) const override { return {}; }
};
struct StubRenderer final : Renderer {
    Status render(const RenderScene&, const Camera&, RenderTarget&) override { return {}; }
    FrameStats last_frame_stats() const override { return {}; }
};
struct StubBulk final : model::BulkTransaction {
    bool step(model::DocumentEditor&, std::chrono::milliseconds) override { return false; }
    void abort(model::DocumentEditor&) override {}
};
struct StubImporter final : ImportProcessor {
    std::span<const std::string_view> extensions() const override { return {}; }
    Result<ImportOutcome> import(const ImportSource&) const override { return {}; }
};
} // namespace


// ── 5. ★ INSTANTIATION COVERAGE (FINAL_A attack 6c). A compile gate only covers what its TU
//    instantiates: a declaration of an ill-formed specialisation, or of a function over an
//    incomplete type, is legal C++ until instantiated. The previous TU named ~30 of ~103 header
//    types, so every other type in the frozen contract was unchecked BY CONSTRUCTION while the gate
//    reported a confident green. `check.ps1` now parses the header for every namespace-scope type
//    and FAILS if any is not named here; the `uninstantiated-type` control proves that check bites.
//    Everything below exists to make that coverage real, not to be pretty.
namespace coverage {

static void math_and_ids() {
    Vec2 v2{}; Vec3 v3{}; Vec4 v4{}; Quat q{}; Trs trs{}; Aabb aabb{}; Obb obb{}; Sphere sph{};
    Diagnostic diag{}; SchemaVersion sv{};
    (void)v2; (void)v3; (void)v4; (void)q; (void)trs; (void)aabb; (void)obb; (void)sph;
    (void)diag; (void)sv;
}

static void registry_types() {
    registry::FieldDesc fd{}; registry::SiblingRules sr{}; registry::TypeSchema ts{};
    (void)fd; (void)sr; (void)ts;
}

static void model_bodies() {
    using namespace echo::model;
    FieldValue fv{}; LevelToken tok{}; LevelIdentity li{}; MeshSubmesh ms{};
    TextureBinding tb{}; TextureMip tm{}; TextureBody txb{}; ShaderStage ss{};
    SoundBankBody sbb{}; SoundEventBody seb{}; FontBody fb{}; LanguageTableBody ltb{};
    UICanvasBody ui{}; ParticleBody pb{}; SkeletonBody sk{}; AnimSetBody as{};
    ProbePlacement pp{}; ProbeSetBody psb{}; IrradianceVolume iv{}; LightParams lp{};
    LightingIntentBody lib{}; CollisionIntentBody cib{}; PostProcessBody ppb{};
    OpaqueRawField orf{}; GamemodeConfig gc{}; BakeKey bk{}; DerivedUpdate du{};
    (void)fv; (void)tok; (void)li; (void)ms; (void)tb; (void)tm; (void)txb; (void)ss;
    (void)sbb; (void)seb; (void)fb; (void)ltb; (void)ui; (void)pb; (void)sk; (void)as;
    (void)pp; (void)psb; (void)iv; (void)lp; (void)lib; (void)cib; (void)ppb; (void)orf;
    (void)gc; (void)bk; (void)du;
    // every ModelFragment alternative, held by value in the variant
    ModelFragment f0{MeshBody{}};        ModelFragment f1{MaterialBody{}};
    ModelFragment f2{TextureBody{}};     ModelFragment f3{ShaderSetBody{}};
    ModelFragment f4{SoundBankBody{}};   ModelFragment f5{SoundEventBody{}};
    ModelFragment f6{FontBody{}};        ModelFragment f7{LanguageTableBody{}};
    ModelFragment f8{UICanvasBody{}};    ModelFragment f9{ParticleBody{}};
    ModelFragment fa{SkeletonBody{}};    ModelFragment fb2{AnimSetBody{}};
    ModelFragment fc{ProbeSetBody{}};    ModelFragment fd2{LightingIntentBody{}};
    ModelFragment fe{CollisionIntentBody{}}; ModelFragment ff{NavIntentBody{}};
    ModelFragment fg{PostProcessBody{}}; ModelFragment fh{OpaqueBody{}};
    ModelFragment fi{std::shared_ptr<ScriptGraphBody>{}};
    (void)f0;(void)f1;(void)f2;(void)f3;(void)f4;(void)f5;(void)f6;(void)f7;(void)f8;(void)f9;
    (void)fa;(void)fb2;(void)fc;(void)fd2;(void)fe;(void)ff;(void)fg;(void)fh;(void)fi;
}

static void field_access_types() {
    using namespace model;
    FieldRef r; (void)r.is_null(); (void)(r == FieldRef{});
    (void)&FieldAccess::resolve; (void)&FieldAccess::read;
}

static void bake_and_package() {
    ProbeCubeArray pca{}; CollisionBodies cb{}; NavVolume nv{}; VisibilityCounts vc{};
    StreamingManifest sm{}; SceneSections sc{}; GpuSidecar gs{};
    (void)pca; (void)cb; (void)nv; (void)vc; (void)sm; (void)sc; (void)gs;
    // every DerivedFragment alternative
    DerivedFragment d0{GiAtlas{}};          DerivedFragment d1{ProbeCubeArray{}};
    DerivedFragment d2{CollisionBodies{}};  DerivedFragment d3{NavVolume{}};
    DerivedFragment d4{VisibilityCounts{}}; DerivedFragment d5{StreamingManifest{}};
    DerivedFragment d6{SceneSections{}};    DerivedFragment d7{GpuSidecar{}};
    (void)d0;(void)d1;(void)d2;(void)d3;(void)d4;(void)d5;(void)d6;(void)d7;
    BakeStore store; (void)store.get(model::BakeKey{}); store.clear();
    Package::IndexEntry ie{}; (void)ie;
    PlayOptions po{}; (void)po;
    // PackageBuilder is only reachable through AssembleCtx::pkg(); naming the type proves it is
    // complete and that its spec-carrying add() is the only way an artifact enters a package (R6).
    PackageBuilder* pbp = nullptr; (void)pbp;
}

static void capture_types() {
    Pose p{}; PreviewContext pc{}; Capture cap{}; CaptureStore cs;
    (void)p; (void)pc; (void)cap; (void)cs.get(CaptureId{0});
}

static void script_types() {
    using namespace echo::script;
    Pin pin{}; NodeInst ni{}; Transition tr{}; Variable var{}; FunctionDef fdf{}; FunctionParam fp{}; Attachment at{};
    NodeExecEvent nee{}; TraceInputs ti{};
    (void)pin; (void)ni; (void)tr; (void)var; (void)fdf; (void)fp; (void)at; (void)nee; (void)ti;

    // The types the IR gained when it was widened under ruling R-SCR-1 so it could hold a graph
    // reconstructed from a shipped script. Named here because `uninstantiated-type` requires every
    // namespace-scope type in the header to be instantiated by this TU: a declaration of an
    // ill-formed specialisation is legal C++ until something instantiates it, so coverage that
    // froze at whatever the file happened to mention would let a broken type through.
    NodeId nid{}; ExitPin ep{}; ConstValue cv{}; ReferentRef rr{}; PortRef pr{}; Place pl{};
    DataEdge de{}; VariablePortEdge vpe{}; VariableWriteEdge vwe{}; LiteralBinding lb{};
    DerivedBinding db{}; ExpressionRoot er{}; SaveCounter sc{};
    (void)nid.slot(); (void)nid.node_hash(); (void)ep.complete(); (void)kExitPinOrdinalCeiling;
    (void)cv; (void)rr; (void)pr;
    (void)(pl == pl); (void)(de == de); (void)(vpe == vpe); (void)(vwe == vwe);
    (void)(lb == lb); (void)(db == db); (void)(er == er); (void)(tr == tr); (void)(sc == sc);
    (void)(var == var); (void)(fdf == fdf); (void)(at == at); (void)(ep == ep); (void)(cv == cv);
    (void)(rr == rr); (void)(pr == pr); (void)(nid == nid);
    (void)VarKind::Rotation; (void)ReferentClass::Variable; (void)PlaceKind::Derived;

    // The IR itself, with every list non-empty, so the vector instantiations are real.
    GraphIR ir;
    ir.asset = "instantiate";
    ir.nodes.push_back(ni); ir.transitions.push_back(tr); ir.variables.push_back(var);
    ir.functions.push_back(fdf); ir.attachments.push_back(at); ir.data_edges.push_back(de);
    ir.variable_port_edges.push_back(vpe); ir.variable_writes.push_back(vwe);
    ir.literal_bindings.push_back(lb); ir.derived_bindings.push_back(db);
    ir.expression_roots.push_back(er);
    (void)ir.while_count; (void)ir.for_count;
}

struct StubReconstructor final : script::ScriptReconstructor {
    Result<script::GraphIR> reconstruct(const script::Dll&) const override { return {}; }
};
struct StubTrace final : script::TraceRecorder {
    std::vector<script::NodeExecEvent> run(const script::Dll&, const script::TraceInputs&) override { return {}; }
};
struct StubService final : Service {
    std::string_view service_name() const override { return "stub"; }
};

static void import_types() {
    ImportSource src{std::filesystem::path{}, std::string{}, std::string{}};
    ImportReport rep; rep.types_refused.push_back(ResourceTypeHash{0});
    (void)rep.complete(); (void)rep.archive_files; (void)rep.files_decoded;
    (void)rep.types_seen; (void)rep.types_decoded;
    ImportOutcome out; out.report = rep;
    (void)src; (void)out;
}

static void persist_and_dist_types() {
    persist::ProjectSettings ps{}; persist::JournaledCommand jc{}; persist::AssetCacheRef ac{};
    persist::RawProject rp{}; persist::LoadedProject lp{}; dist::MountOptions mo{};
    (void)ps; (void)jc; (void)ac; (void)rp; (void)lp; (void)mo;
    persist::ExportTargets et{}; persist::QuestExportSettings qe{};
    qe.runtime = persist::QuestRuntime::Nevr;
    (void)(et == et); (void)(qe == qe);
    ServiceLocator sl; (void)sl.get("stub");
}

// ★ LINK CLOSURE. `check_link.cpp` supplies one stub definition per declared out-of-line symbol, but
//   a definition is only PROVEN NECESSARY if this TU odr-uses it — otherwise the linker never asks
//   for it and the `unlinkable` control cannot fire. Everything reachable from outside is called
//   here. NOT reachable, and honestly recorded rather than silently uncovered: the members of types
//   whose constructor is private by design (`AssembleCtx`, `PackageBuilder`, `DocumentEditor`,
//   `Package`), which exist precisely so that only assemble()/CommandStack can make one. Their
//   definitions are proven to COMPILE against the contract; their link necessity is proven when the
//   real producers exist (ASM-Core / DM-Commands), and `contracts-compile` reports the fraction.
static int link_closure() {
    // ★ FB-4: the admissibility declaration is named here so the coverage arm counts it. A type the
    //   check TU never names is a type the compile gate does not cover (13 §5.2's second rule).
    BakeStage::OracleDecl od{}; (void)od.kind; (void)od.comparator; (void)od.ground_truth;
    (void)od.invariant; (void)od.sensitivity_floor; (void)od.discrimination; (void)od.corpus_size;
    (void)rad_hash("mpl_arena_a");
    (void)signed64_less(1, 2);
    (void)registry::schema(CsNameHash{0});
    (void)registry::state(SpecId{0});
    model::Document a, b; (void)model::field_equal(a, b);
    (void)assemble(a);
    Result<Package> rp; (void)rp;
    (void)build_and_play(a, PlayOptions{});
    (void)IdentityFactory::mint("scratch_level");
    (void)persist::read_raw(std::filesystem::path{"p"});
    (void)persist::migrate_and_parse(persist::RawProject{});
    (void)persist::load(std::filesystem::path{"p"});
    (void)persist::save(a, persist::ProjectSettings{}, std::span<const persist::JournaledCommand>{},
                        std::filesystem::path{"p"});
    (void)dist::launch_by_hash(ResourceNameHash{0}, PlayOptions{});
    ServiceLocator sl; sl.provide(nullptr); (void)sl.get("x");
    CaptureStore cs; (void)cs.derive_artifact(CaptureId{0}, ArtifactKind::ProbeField);
    BakeStore bs; bs.put(model::BakeKey{}, DerivedFragment{GiAtlas{}});
    return 0;
}

static void verify_types() {
    using namespace verify;
    ExitOracle o{Evidence::ByteRoundTrip, SpecId{0}, SpecId{0}, SpecId{0}, SpecId{0}, SpecId{0}, 0u};
    Probe pr{SpecId{0}, SpecId{0}, SpecId{0}, true};
    StimulusSet ss; ss.points.push_back(Stimulus{Vec3{}, Vec3{}, 0.f, 0.f});
    Rung r; r.probes.push_back(pr);
    LaunchRecord lr{};
    (void)o; (void)ss; (void)r; (void)lr;
    (void)Evidence::Differential; (void)Evidence::PhysicsProbe; (void)Evidence::PixelCompare;
    (void)Evidence::TraceCompare; (void)Evidence::InEngineBinding;
}

// Types the earlier coverage functions never named, and the VISZONES model.
static void later_types() {
    (void)sizeof(Rgb);
    {
        using namespace echo::model;
        (void)sizeof(ScenePropRow); (void)sizeof(SceneShape); (void)sizeof(SceneNode); (void)sizeof(MaterialParam);
        (void)sizeof(TextureTint); (void)sizeof(MaterialEditBody); (void)sizeof(KeptRange); (void)sizeof(ModelCut);
        (void)sizeof(ModelEditBody); (void)sizeof(DeltaOp); (void)sizeof(ByteDelta); (void)sizeof(FieldDelta);
        (void)sizeof(EngineLimitRequest); (void)sizeof(SkySettings); (void)sizeof(KitInstance); (void)sizeof(LevelFacts);
        (void)sizeof(SceneLight); (void)sizeof(ScriptConstEdit); (void)sizeof(StockGraphEdit); (void)sizeof(BackdropPiece);
        (void)sizeof(BackdropMaterial); (void)sizeof(BackdropSourceRow); (void)sizeof(BackdropSource);
        (void)sizeof(StockGraphEdits); (void)sizeof(CanvasFieldEdit);
        VisZoneModel zones;
        zones.stock.push_back(VisStockZoneEdit{3, false, Obb{}, VisZoneMode::Rules, "stock"});
        zones.user.push_back(VisUserZone{1, "user", Obb{}, VisZoneMode::AllVisible});
        zones.sees.push_back(VisSeesOverride{kVisStockZoneBit | 3, 1, VisSees::Hide});
        VisObjectRule rule{ActorNameHash{1}, VisRuleKind::Zones, {1}};
        (void)(zones == zones); (void)zones.empty(); (void)(rule == rule);
        (void)vis_bits_equal(zones.user[0].box, zones.user[0].box);
        QuestOverrides quest;
        quest.actors.push_back(QuestActorOverride{ActorNameHash{1}, QuestActorOverride::Kind::LodBias, 0, -1});
        quest.textures.push_back(QuestTextureSetting{"t", "6x6", 0});
        (void)(quest == quest); (void)quest.empty();
    }
    (void)sizeof(script::AccessorOrder);
    (void)sizeof(persist::SharedBytes);
}

// FW-HEXFIX (P0a's NameHole, P3's socket key) and the feature types added after this TU last grew.
static void hexfix_and_feature_types() {
    using namespace echo::model;
    foundation::NameHole hole{4, 7, foundation::IdKind::Material, Diagnostic::Subject};
    Diagnostic diag;
    diag.name_holes.push_back(hole);
    (void)(hole == diag.name_holes[0]); (void)name_hole_text(diag, hole.field);
    const SocketId key{SocketKeyKind::Tex, 9};
    const EditedSocket keyed{key}, unnamed{};
    (void)(keyed == unnamed); (void)(keyed == std::string_view("colour")); (void)keyed.key(); (void)keyed.name();
    (void)(key <=> key);
    MaterialBody body;
    body.user_edited.push_back(keyed);
    MeshLodBand band{ResourceId{}, 0.f, 10.f, 1, {0}};
    (void)band.near_submesh.size();
    HueShift hue{};
    (void)(hue == hue);
    particle::EffectParam param{};
    EffectEmitterRef emitter{};
    ParticleEffectEditBody effect{};
    effect.defaults.push_back(param); effect.emitters.push_back(emitter);
    (void)(param == param); (void)(emitter == emitter); (void)(effect == effect);
    DerivedMark mark{};
    FeatureOrigin origin{};
    (void)(mark == mark); (void)(origin == origin);
}

static int touch_all() {
    later_types();
    hexfix_and_feature_types();
    (void)link_closure();
    math_and_ids(); registry_types(); model_bodies(); bake_and_package();
    field_access_types();
    capture_types(); script_types(); persist_and_dist_types(); import_types();
    StubReconstructor sr; StubTrace st; StubService sv;
    (void)sr; (void)st; (void)sv;
    verify_types();
    return 0;
}

} // namespace coverage

int contracts_smoke() {
    auto d = make_doc();
    StubCodec c; StubStage s; StubBake b; StubCmd k; StubBackend sb; StubRenderer r; StubImporter im;
    StubBulk bt; StubLadder ld;
    (void)c; (void)s; (void)b; (void)k; (void)sb; (void)r; (void)im; (void)bt; (void)ld;
    (void)status_path(); (void)result_path(); (void)frag_path(); (void)derived_path();
    (void)coverage::touch_all();
    return static_cast<int>(d.actors.size() + d.resources.size());
}
