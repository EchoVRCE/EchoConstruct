// The server half of made-up scripts as programs (FORMAT.md section 10.3).
//   zone_points  what only shows something goes, "am I the server" is worked out, what remains is linked and numbered right
//   only_shown   a script that only shows something: no program, nothing reported
//   named_gap    a step no program can hold: no program, the step and the reason are named
//   by_name      a call to another script gives its values by the parameters' names, not by their order
//   same_inputs, event_held, read_back  objects by number, "to the server", loops that hold an event, outputs read back
//   exits_by_name  a question's exits go by their names; graphs number them in any order
//   empty_starts a start that only shows something keeps its place, so later threads have the numbers of the players' games
//   creates      an object made behind neither "am I the server" nor "is it the local player" is marked `unasked`
//   parts        a timeline's parts all begin in the same frame, in the game's order
//   threads      the server has as many threads as the compiled script, so both drop the same events
//   server_inputs  an input only a server knows is in its program and not in the game's own script
//   misleading   steps are sorted by what they do in the game, whatever their name says
// Usage, from the source root: server_program_tests
#include <echo/codecs/component_space_keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/server_program.hpp>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>

using namespace echo;
using namespace echo::script;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

AuthoredGraph graph(const std::string& name, const std::string& text) {
    auto g = parse_graph("emk2-graph 2\n" + text);
    check(g.ok(), name + " is read" + (g.ok() ? "" : ": " + g.diagnostics()[0].message));
    return g.ok() ? std::move(g).value() : AuthoredGraph{};
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// Entering a zone counts a point and plays a sound; a light behind "not the server" is only for the players.
const char* const kZonePoints = "var\tpoints\tint\t00000000000000a3\t-\n"
                                "node\t1\tOnEvent\t0\t0\n"
                                "lit\t1\tevent\t2\t00000000000000e1\t\\0\n"
                                "node\t2\tBranch\t0\t0\n"
                                "node\t3\tR15NetGameExpression\t0\t0\n"
                                "node\t4\tPlaySoundNode\t0\t0\n"
                                "node\t5\tR15NetSetInt\t0\t0\n"
                                "lit\t5\tname\t2\t00000000000000c1\t\\0\n"
                                "node\t6\tAddIntegers\t0\t0\n"
                                "lit\t6\tb\t0\t1\t\\0\n"
                                "node\t7\tSetVariable\t0\t0\n"
                                "nvar\t7\tpoints\n"
                                "node\t8\tPlaySoundNode\t0\t0\n"
                                "link\t1\t0\t2\n"
                                "data\t3\tisserver\t2\tcondition\n"
                                "link\t2\t0\t4\n"
                                "link\t2\t1\t8\n"
                                "link\t4\t0\t7\n"
                                "read\tpoints\t6\ta\n"
                                "data\t6\tresult\t7\tvalue\n"
                                "link\t7\t0\t5\n"
                                "read\tpoints\t5\tvalue\n";

const char* const kOnlyShown = "node\t1\tOnStart\t0\t0\n"
                               "node\t2\tPlaySoundNode\t0\t0\n"
                               "link\t1\t0\t2\n";

const char* const kNamedGap = "node\t1\tOnStart\t0\t0\n"
                              "node\t2\tCallExternalFunction\t0\t0\n"
                              "lit\t2\tfunction\t2\t00000000000000f1\t\\0\n"
                              "lit\t2\twait\t4\t1\t\\0\n"
                              "var\tanswer\tint\t00000000000000a1\t-\n"
                              "read\tanswer\t2\tout0:00000000000000d1\n"
                              "node\t3\tR15NetSetInt\t0\t0\n"
                              "lit\t3\tname\t2\t00000000000000c1\t\\0\n"
                              "read\tanswer\t3\tvalue\n"
                              "link\t1\t0\t2\n"
                              "link\t2\t0\t3\n";

const char* const kCalled = "node\t1\tFunctionEntry\t0\t0\n"
                            "node\t2\tR15NetSetInt\t0\t0\n"
                            "lit\t2\tname\t2\t00000000000000c1\t\\0\n"
                            "lit\t2\tvalue.fparam\t0\t4\t\\0\n"
                            "func\tadd\t1\t00000000000000f1\t0\t1\t0\n"
                            "param\tfirst\tint\t00000000000000d1\n"
                            "param\tsecond\tint\t00000000000000d2\n"
                            "link\t1\t0\t2\n";

const char* const kCaller = "node\t1\tOnStart\t0\t0\n"
                            "node\t2\tCallExternalFunction\t0\t0\n"
                            "lit\t2\tfunction\t2\t00000000000000f1\t\\0\n"
                            "lit\t2\targ0:00000000000000d2\t0\t7\t\\0\n"
                            "lit\t2\targ1:00000000000000d1\t0\t9\t\\0\n"
                            "link\t1\t0\t2\n";

// A player changes team and one stays dead when next beaten; `userid` and `hold` are the server's own inputs.
const char* const kServerInputGraph = "node\t1\tOnStart\t0\t0\n"
                                      "node\t2\tR15NetChangeTeamNode\t0\t0\n"
                                      "lit\t2\tnewteamid\t0\t1\t\\0\n"
                                      "node\t3\tR15DamageableRespawnNode\t0\t0\n"
                                      "link\t1\t0\t2\n"
                                      "link\t2\t0\t3\n";
const char* const kServerInputsSet = "lit\t3\thold\t4\t1\t\\0\n"
                                     "node\t4\tAddIntegers\t0\t0\n"
                                     "lit\t4\tb\t0\t1\t\\0\n"
                                     "node\t5\tAddIntegers\t0\t0\n"
                                     "lit\t5\ta\t0\t2\t\\0\n"
                                     "lit\t5\tb\t0\t3\t\\0\n"
                                     "data\t5\tresult\t4\ta\n"
                                     "data\t4\tresult\t2\tuserid\n";

// An object given by its number alone is switched on, and an event goes to the server.
const char* const kSameInputs = "var\tdoor\tactor\t00000000000000a3\t-\n"
                                "node\t1\tOnEvent\t0\t0\n"
                                "lit\t1\tevent\t2\t00000000000000e1\t\\0\n"
                                "node\t2\tEnableActorNode\t0\t0\n"
                                "lit\t2\tenable\t4\t1\t\\0\n"
                                "read\tdoor\t2\tactor.nodeid\n"
                                "node\t3\tR15NetPeerExpression\t0\t0\n"
                                "node\t4\tR15NetSendEventNode\t0\t0\n"
                                "lit\t4\tname\t2\t00000000000000e2\t\\0\n"
                                "data\t3\tserver\t4\tpeer\n"
                                "link\t1\t0\t2\n"
                                "link\t2\t0\t4\n";

// The event starts these steps again only once the loop has ended, though the loop only shows something.
const char* const kEventHeld = "node\t1\tOnEvent\t0\t0\n"
                               "lit\t1\tevent\t2\t00000000000000e1\t\\0\n"
                               "node\t2\tR15NetSetInt\t0\t0\n"
                               "lit\t2\tname\t2\t00000000000000c1\t\\0\n"
                               "node\t3\tWhile\t0\t0\n"
                               "node\t4\tPlaySoundNode\t0\t0\n"
                               "link\t1\t0\t2\n"
                               "link\t2\t0\t3\n"
                               "link\t3\t0\t4\n";

// Two starts and two listeners of one event, the first of each only for show; nothing else hears the third event.
const char* const kEmptyStarts = "node\t1\tOnStart\t0\t0\n"
                                 "node\t2\tPlaySoundNode\t0\t0\n"
                                 "node\t3\tOnStart\t0\t0\n"
                                 "node\t4\tR15NetSetInt\t0\t0\n"
                                 "lit\t4\tname\t2\t00000000000000c1\t\\0\n"
                                 "node\t5\tOnEvent\t0\t0\n"
                                 "lit\t5\tevent\t2\t00000000000000e1\t\\0\n"
                                 "node\t6\tPlaySoundNode\t0\t0\n"
                                 "node\t7\tOnEvent\t0\t0\n"
                                 "lit\t7\tevent\t2\t00000000000000e1\t\\0\n"
                                 "node\t8\tR15NetSetInt\t0\t0\n"
                                 "lit\t8\tname\t2\t00000000000000c2\t\\0\n"
                                 "node\t9\tOnEvent\t0\t0\n"
                                 "lit\t9\tevent\t2\t00000000000000e3\t\\0\n"
                                 "node\t10\tPlaySoundNode\t0\t0\n"
                                 "link\t1\t0\t2\n"
                                 "link\t3\t0\t4\n"
                                 "link\t5\t0\t6\n"
                                 "link\t7\t0\t8\n"
                                 "link\t9\t0\t10\n";

const char* const kReadBack = "node\t1\tFunctionEntry\t0\t0\n"
                              "node\t2\tSetFunctionOutputInt\t0\t0\n"
                              "lit\t2\toutput.fparam\t0\t0\t\\0\n"
                              "lit\t2\tvalue\t0\t7\t\\0\n"
                              "node\t3\tR15NetSetInt\t0\t0\n"
                              "lit\t3\tname\t2\t00000000000000c1\t\\0\n"
                              "lit\t3\tvalue.fparam\t0\t0\t\\0\n"
                              "func\tcount\t1\t00000000000000f1\t0\t1\t0\n"
                              "param\tresult\tint\t00000000000000d1\n"
                              "link\t1\t0\t2\n"
                              "link\t2\t0\t3\n";

// Both questions with their exits numbered the other way round: 0 is `client` and `notlocal`.
const char* const kExitsByName = "node\t1\tOnEvent\t0\t0\n"
                                 "lit\t1\tevent\t2\t00000000000000e1\t\\0\n"
                                 "node\t2\tR15NetIsServerNode\t0\t0\n"
                                 "exit\t2\t0\t41d2c4311326090a\n"
                                 "exit\t2\t1\t41d2d4380835020c\n"
                                 "node\t3\tR15NetLocalPlayerNode\t0\t0\n"
                                 "exit\t3\t0\t38e2801b26fc856a\n"
                                 "exit\t3\t1\te32dc7d6d68c45bc\n"
                                 "node\t4\tR15NetSetInt\t0\t0\n"
                                 "lit\t4\tname\t2\t00000000000000c1\t\\0\n"
                                 "node\t5\tR15NetSetInt\t0\t0\n"
                                 "lit\t5\tname\t2\t00000000000000c2\t\\0\n"
                                 "node\t6\tR15NetSetInt\t0\t0\n"
                                 "lit\t6\tname\t2\t00000000000000c3\t\\0\n"
                                 "link\t1\t0\t2\n"
                                 "link\t2\t0\t4\n"
                                 "link\t2\t1\t3\n"
                                 "link\t3\t0\t5\n"
                                 "link\t3\t1\t6\n";

// 3 is made behind "am I the server", 5 behind "is it the local player", 6 behind neither, 8 in a function called behind the first.
const char* const kCreates = "node\t1\tOnEvent\t0\t0\n"
                             "lit\t1\tevent\t2\t00000000000000e1\t\\0\n"
                             "node\t2\tR15NetIsServerNode\t0\t0\n"
                             "node\t3\tR15NetPooledActorCreateNode\t0\t0\n"
                             "node\t4\tR15NetLocalPlayerNode\t0\t0\n"
                             "node\t5\tR15NetPooledActorCreateNode\t0\t0\n"
                             "node\t6\tR15NetPooledActorCreateNode\t0\t0\n"
                             "node\t7\tFunctionEntry\t0\t0\n"
                             "node\t8\tR15NetPooledActorCreateNode\t0\t0\n"
                             "node\t9\tCallFunction\t0\t0\n"
                             "nvar\t9\tmake\n"
                             "func\tmake\t7\t00000000000000f1\t0\t0\t0\n"
                             "link\t1\t0\t2\n"
                             "link\t2\t0\t3\n"
                             "link\t3\t0\t9\n"
                             "link\t2\t1\t4\n"
                             "link\t4\t0\t5\n"
                             "link\t4\t1\t6\n"
                             "link\t7\t0\t8\n";

// Three parts begin together.
const char* const kParts = "node\t1\tOnStart\t0\t0\n"
                           "node\t2\tPlayTimeline\t0\t0\n"
                           "node\t3\tR15NetSetInt\t0\t0\n"
                           "lit\t3\tactorname\t2\tffffffffffffffff\t\\0\n"
                           "lit\t3\tlocalvars\t4\t0\t\\0\n"
                           "lit\t3\tname\t2\t00000000000000c1\t\\0\n"
                           "node\t4\tR15NetSetInt\t0\t0\n"
                           "lit\t4\tname\t2\t00000000000000c2\t\\0\n"
                           "node\t5\tR15NetSetInt\t0\t0\n"
                           "lit\t5\tname\t2\t00000000000000c3\t\\0\n"
                           "link\t1\t0\t2\n"
                           "play\t2\t3\t0\n"
                           "play\t2\t4\t0\n"
                           "play\t2\t5\t0\n";

// Up to 12 at once, each in a loop.
const char* const kBusy = "node\t1\tOnEvent\t0\t0\n"
                          "lit\t1\tevent\t2\tcdc0e72a584fec3c\t\\0\n"   // nevt_button_pressed
                          "lit\t1\tlimit\t0\tc\t\\0\n"
                          "node\t2\tForLoop\t0\t0\n"
                          "lit\t2\tcount\t0\t3\t\\0\n"
                          "node\t3\tR15NetSetInt\t0\t0\n"
                          "lit\t3\tname\t2\t00000000000000c1\t\\0\n"
                          "link\t1\t0\t2\n"
                          "link\t2\t0\t3\n";

// Two questions about parts and one about another object's own variable decide what is written.
const char* const kAsksLevel = "var\tlamp\tactor\t00000000000000a7\t-\n"
                               "node\t1\tOnEvent\t0\t0\n"
                               "lit\t1\tevent\t2\t00000000000000e1\t\\0\n"
                               "node\t2\tR15NetSetInt\t0\t0\n"
                               "lit\t2\tname\t2\t00000000000000c1\t\\0\n"
                               "node\t3\tR15NetInt\t0\t0\n"
                               "lit\t3\tactorname\t2\t00000000000000a1\t\\0\n"
                               "lit\t3\tlocalvars\t4\t1\t\\0\n"
                               "lit\t3\tname\t2\t00000000000000c2\t\\0\n"
                               "node\t4\tBranch\t0\t0\n"
                               "node\t5\tComponentExistsExpression\t0\t0\n"
                               "lit\t5\ttype\t2\t00000000000000d1\t\\0\n"
                               "node\t6\tBranch\t0\t0\n"
                               "node\t7\tComponentExistsExpression\t0\t0\n"
                               "lit\t7\ttype\t2\t00000000000000d1\t\\0\n"
                               "link\t1\t0\t4\n"
                               "data\t5\toutput\t4\tcondition\n"
                               "link\t4\t0\t6\n"
                               "read\tlamp\t7\tactor\n"
                               "data\t7\toutput\t6\tcondition\n"
                               "link\t6\t0\t2\n"
                               "data\t3\tvalue_out\t2\tvalue\n";

// Two steps the match hangs on whose names sound like the player's own screen, one no server can do, one for the eye only.
const char* const kMisleading = "node\t1\tOnStart\t0\t0\n"
                                "node\t2\tR15NetEnableFriendlyFireNode\t0\t0\n"
                                "lit\t2\tenable\t4\t1\t\\0\n"
                                "node\t3\tR15NetSetLobbyOwnerIntNode\t0\t0\n"
                                "node\t4\tR15NetTimeBubbleActivateNode\t0\t0\n"
                                "node\t5\tLensEffectNode\t0\t0\n"
                                "link\t1\t0\t2\n"
                                "link\t2\t0\t3\n"
                                "link\t3\t0\t4\n"
                                "link\t4\t0\t5\n";

std::string hex(u64 v) {
    char out[17];
    std::snprintf(out, sizeof out, "%016llx", static_cast<unsigned long long>(v));
    return out;
}

// Every script module of the game: its states can be read, or it has none.
void every_modules_states(const std::filesystem::path& game) {
    std::size_t modules = 0, unread = 0, with = 0, states = 0;
    for (const auto& file : std::filesystem::directory_iterator(game / "StreamingScriptWin10")) {
        std::ifstream in(file.path(), std::ios::binary);
        const auto    module = ScriptModule::open({std::istreambuf_iterator<char>(in), {}}, file.path().stem().string());
        const auto    read = module.ok() ? script_states(module.value()) : Result<std::vector<ScriptState>>(std::vector<Diagnostic>(module.diagnostics().begin(), module.diagnostics().end()));
        ++modules;
        if (!read.ok()) ++unread;
        else states += read.value().size(), with += !read.value().empty();
    }
    check(modules == 567 && unread == 0 && with == 2 && states == 18,
          "states of the game's modules: " + std::to_string(modules) + " read, " + std::to_string(unread) + " not, " + std::to_string(with) + " with states, " + std::to_string(states) + " in all");
}

}  // namespace

int main(int argc, char** argv) {
    const auto catalog = NodeCatalog::load("tools/script-harness/catalog", "data/script_exit_pins.tsv");
    if (!catalog.ok()) {
        std::printf("FAIL  the step list: %s\n", catalog.diagnostics()[0].message.c_str());
        return 1;
    }
    const NodeCatalog& c = catalog.value();
    ServerContext      nothing_known;
    nothing_known.objects.emplace();
    const auto alone = [&](const AuthoredGraph& g) {
        const ServerScript only{1, &g};
        auto               p = server_program(g, c, server_context({&only, 1}, c, nothing_known), 1);
        check(p.ok(), "a program or its reasons come back");
        return p.ok() ? std::move(p).value() : ServerProgram{};
    };

    const ServerProgram points = alone(graph("zone_points", kZonePoints));
    check(points.gaps.empty() && points.needs == std::vector<std::string>{"R15NetSetInt"}, "zone_points: the server only needs the shared variable's step");
    check(has(points.json, "\"steps\":[{\"id\":\"7\",\"do\":\"SetVariable\",\"var\":0,\"in\":{\"value\":{\"x\":1}},\"next\":[1]},"
                           "{\"id\":\"5\",\"do\":\"R15NetSetInt\",\"in\":{\"name\":{\"s\":\"00000000000000c1\"},\"value\":{\"x\":0}}}]"),
          "zone_points: its two steps, without the test and the sounds");
    check(points.shared.size() == 1 && points.shared.begin()->name == 0xc1 && points.shared.begin()->written, "zone_points: the shared variable is listed");

    const ServerProgram asks = alone(graph("asks_level", kAsksLevel));
    check(asks.locals == std::vector<LocalVar>{{0xc2, VarKind::Int, {0xa1, {}}}}, "asks_level: the variable an object keeps for itself, with its object");
    check(asks.asked_parts == std::vector<AskedObject>{{0, {}}, {~0ull, "lamp"}}, "asks_level: whose parts, the script's own object and the one in a variable");

    // Requirement: the export learns which component values a script needs from the level, and of which object.
    const auto teams = [&](const std::string& set) {
        const std::string text = "var\tlamp\tactor\t00000000000000a7\t-\nnode\t1\tOnEvent\t0\t0\nlit\t1\tevent\t2\t00000000000000e1\t\\0\n"
                                 "node\t2\tR15NetActivateExplosionNode\t0\t0\nread\tlamp\t2\tactor\nlink\t1\t0\t2\n" + set;
        std::vector<std::pair<std::string, std::string>> out;
        for (const AskedValue& v : alone(graph("blast", text.c_str())).asked_values) out.emplace_back(v.value->field, v.of ? v.of->variable : "any");
        return out;
    };
    const auto fixed = teams(""), picked = teams("node\t3\tOnStart\t0\t0\nnode\t4\tSetVariable\t0\t0\nnvar\t4\tlamp\nlit\t4\tvalue\t2\t00000000000000a2\t\\0\nlink\t3\t0\t4\n");
    check(fixed.size() == 7 && fixed[0] == std::pair<std::string, std::string>("neardamageradius", "lamp"), "an explosion's seven values, of the object in a variable");
    check(picked.size() == 7 && picked[0].second == "any", "and of any object once a step sets that variable");
    {
        const AuthoredGraph blast = graph("blast", "var\tlamp\tactor\t00000000000000a7\t-\nnode\t1\tOnEvent\t0\t0\nlit\t1\tevent\t2\t00000000000000e1\t\\0\n"
                                                   "node\t2\tR15NetActivateExplosionNode\t0\t0\nread\tlamp\t2\tactor\nlink\t1\t0\t2\n");
        const auto          other_sets = [&](const std::string& variable) {
            const AuthoredGraph other = graph("other", "node\t1\tOnStart\t0\t0\nnode\t2\tSetExternalScriptActor\t0\t0\nlit\t2\tname\t2\t" + variable + "\t\\0\nlit\t2\tvalue\t2\t00000000000000a2\t\\0\nlink\t1\t0\t2\n");
            const ServerScript  all[] = {{1, &blast}, {2, &other}};
            const auto          half = server_program(blast, c, server_context(all, c, nothing_known), 1);
            return half.ok() && half.value().asked_values.size() == 7 && !half.value().asked_values.front().of;
        };
        check(other_sets("00000000000000a7") && !other_sets("00000000000000a8"), "or once another script sets it, but not when that sets a different one");
    }
    {
        std::ifstream table(ECHO_SOURCE_DIR "/data/scripts/component_values.tsv");
        std::string   line, ours, theirs;
        while (std::getline(table, line))
            if (!line.empty() && line[0] != '#') theirs += line.substr(0, line.find('\r')) + "\n";
        for (const ComponentValue& v : component_values()) {
            const auto key_of = std::ranges::find(codecs::component_space_keys(), std::string(v.type) + "Win10", &codecs::ComponentSpaceKey::type_name);
            char       key[17];
            std::snprintf(key, sizeof key, "%016llx", static_cast<unsigned long long>(key_of->key));
            ours += std::string(v.step) + "\t" + std::string(v.output) + "\t" + std::string(v.type) + "\t" + key + "\t" + std::string(v.field) + "\t" + std::string(v.kind) + "\n";
        }
        check(ours == theirs, "the table of component values is the one shared with the server");
    }

    // Requirement: a server learns the states of a script the maker took over from the game, each with the functions the script has for it.
    {
        const std::string text = "node\t1\tFunctionEntry\t0\t0\nnode\t2\tR15NetSetInt\t0\t0\nlit\t2\tname\t2\t00000000000000c1\t\\0\nlit\t2\tvalue\t0\t1\t\\0\n"
                                 "func\ton_open\t1\t" + hex(rad_hash_seeded(0x51, "enter")) + "\t0\t1\t0\nlink\t1\t0\t2\n"
                                 "node\t3\tOnStart\t0\t0\nnode\t4\tTransitionStateNode\t0\t0\nlit\t4\tstatename\t2\t0000000000000071\t\\0\nlink\t3\t0\t4\n";
        const AuthoredGraph door = graph("states", text);
        const ServerScript  one{1, &door, {{0x61, 0x71, 0x51}, {0x61, 0x72, 0x52}}};
        const auto          states = server_program(door, c, server_context({&one, 1}, c, nothing_known), 1);
        check(states.ok() && has(states.value().json, "\"states\":[{\"stack\":\"0000000000000061\",\"name\":\"0000000000000071\",\"enter\":0},{\"stack\":\"0000000000000061\",\"name\":\"0000000000000072\"}],\"steps\""),
              "states: in the game's order, with the numbers of their functions");
        check(!has(alone(door).json, "\"states\""), "states: a script without any has no list");
    }
    // Requirement: what runs only when another script starts this one stands in its own list, and a sub script's step names it as the game does.
    {
        const ServerProgram run = alone(graph("run by others", "node\t1\tOnRun\t0\t0\nnode\t2\tR15NetSetInt\t0\t0\nlit\t2\tname\t2\t00000000000000c1\t\\0\nlit\t2\tvalue\t0\t1\t\\0\n"
                                                               "node\t3\tSubScriptNode\t0\t0\nlit\t3\tactorname\t2\t00000000000000a2\t\\0\nlink\t1\t0\t2\nlink\t2\t0\t3\n"));
        check(has(run.json, "\"starts\":[],\"run\":[{\"step\":0}],\"functions\""), "run: a thread of its own list, and none that begins with the match");
        check(has(run.json, "\"component\":{\"s\":\"" + hex(static_cast<u64>(rad_hash("script_00000003"))) + "\"}"), "run: a sub script goes by the name the game makes of the step's number");
    }
    // Requirement: the object of a step counts whatever its input is called, and spawn points are asked for by team and number.
    {
        const auto asked = alone(graph("bodies", "node\t1\tOnStart\t0\t0\nnode\t2\tR15PhysicsEnableExclusionMaskNode\t0\t0\nlit\t2\tactorname\t2\t00000000000000a2\t\\0\nlink\t1\t0\t2\n")).asked_values;
        check(asked.size() == 3 && asked.front().of && asked.front().of->object == 0xa2, "bodies: the three numbers of the object the step names");
    }
    if (argc > 1) every_modules_states(argv[1]);

    const ServerProgram shown = alone(graph("only_shown", kOnlyShown));
    check(shown.json.empty() && shown.gaps.empty(), "only_shown: no program, nothing missing");

    const ServerProgram gap = alone(graph("named_gap", kNamedGap));
    check(gap.json.empty() && gap.gaps.size() == 1 && gap.gaps[0].node.node_hash() == 2 && !gap.gaps[0].why.empty(), "named_gap: the step is named with a reason");

    const AuthoredGraph called = graph("by_name (called)", kCalled), caller = graph("by_name (caller)", kCaller);
    const ServerScript  both[] = {{1, &called}, {2, &caller}};
    const auto          p = server_program(caller, c, server_context(both, c, nothing_known), 2);
    check(p.ok() && has(p.value().json, "\"p1\":{\"i\":7},\"p0\":{\"i\":9}"), "by_name: each value goes to the parameter of its name");

    std::string reads_real = kCalled, gives_bits = kCaller;
    reads_real.replace(reads_real.find("param\tsecond\tint"), 16, "param\tsecond\treal");
    gives_bits.replace(gives_bits.find("d2\t0\t7"), 6, "d2\t0\t3e800000");
    const AuthoredGraph called_real = graph("bits_of_a_real (called)", reads_real.c_str()), caller_bits = graph("bits_of_a_real (caller)", gives_bits.c_str());
    const ServerScript  pair[] = {{1, &called_real}, {2, &caller_bits}};
    const auto          bits = server_program(caller_bits, c, server_context(pair, c, nothing_known), 2);
    check(bits.ok() && has(bits.value().json, "\"p1\":{\"r\":0.25},\"p0\":{\"i\":9}"), "bits_of_a_real: a real number a compiled call gives as whole bits is a real number");

    const ServerProgram same = alone(graph("same_inputs", kSameInputs));
    check(has(same.json, "\"do\":\"EnableActorNode\",\"in\":{\"actor\":{\"x\":"), "same_inputs: an object given by its number is the step's object");
    check(has(same.json, "[\"ask\",\"R15NetPeerExpression\",\"server\",{}]"), "same_inputs: \"the server\" as a receiver is asked for, it isn't yes or no");
    check(has(alone(graph("event_held", kEventHeld)).json, "\"do\":\"While\""), "event_held: the loop that holds the event stays");
    check(has(alone(graph("read_back", kReadBack)).json, "\"do\":\"SetFunctionOutputInt\""), "read_back: an output the function reads itself is written");

    const std::string by_name = alone(graph("exits_by_name", kExitsByName)).json;
    check(!has(by_name, "\"id\":\"4\"") && has(by_name, "\"id\":\"3\",\"do\":\"R15NetLocalPlayerNode\""), "exits_by_name: the server leaves by `server`, whatever its number");
    check(has(by_name, "\"do\":\"R15NetLocalPlayerNode\",\"next\":[2,1]},{\"id\":\"5\""), "exits_by_name: `notlocal` is always exit 1");

    const std::string places = alone(graph("empty_starts", kEmptyStarts)).json;
    check(has(places, "\"starts\":[{\"on\":\"start\",\"step\":2},{\"on\":\"start\",\"step\":0},"
                      "{\"on\":\"event\",\"event\":\"00000000000000e1\",\"step\":2,\"limit\":{\"i\":1}},"
                      "{\"on\":\"event\",\"event\":\"00000000000000e1\",\"step\":1,\"limit\":{\"i\":1}}]") &&
              has(places, "{\"id\":\"nothing\",\"do\":\"Branch\"}],"),
          "empty_starts: those for show stand in their places and end at once; an event nobody else hears has none");

    // node 6 is only reached by players' games
    const std::string behind = alone(graph("creates", kCreates)).json;
    check(has(behind, "\"id\":\"3\",\"do\":\"R15NetPooledActorCreateNode\"") && has(behind, "\"id\":\"8\",\"do\":\"R15NetPooledActorCreateNode\"") && !has(behind, "unasked"),
          "creates: one behind \"am I the server\" isn't marked, nor in a function called there");
    std::string open = kCreates;
    open.replace(open.find("link\t1\t0\t2\n"), 11, "link\t1\t0\t4\n");
    const std::string unasked = alone(graph("creates (no server question)", open)).json;
    check(has(unasked, "\"id\":\"5\",\"do\":\"R15NetPooledActorCreateNode\"}") &&
              has(unasked, "\"id\":\"6\",\"do\":\"R15NetPooledActorCreateNode\",\"in\":{\"unasked\":{\"b\":true}}"),
          "creates: one behind neither question is marked, one behind `local` isn't");

    const std::string parts = alone(graph("parts", kParts)).json;
    check(has(parts, "\"next\":[5]}") && has(parts, "{\"id\":\"2.2\",\"do\":\"Fork\",\"next\":[1,3]},{\"id\":\"2.1\",\"do\":\"Fork\",\"next\":[4,2]}"),
          "parts: the first part's thread begins the others in their order, so none begins a frame late");
    check(has(parts, "\"in\":{\"localvars\":{\"b\":false},\"actorname\":{\"s\":\"ffffffffffffffff\"},\"name\":"),
          "parts: a step's inputs stand in the order the game asks for them, not by name");

    const AuthoredGraph busy = graph("threads", kBusy);
    const auto          compiled = generate(busy, c, model::Document{}, "threads");
    check(compiled.ok() && has(compiled.value().cpp, "script_get_thread_count() { return 24; }"),
          "threads: 12 rounds of the event, each with its loop's body" + (compiled.ok() ? "" : ": " + compiled.diagnostics()[0].message));
    check(has(alone(busy).json, "\"threads\":24,"), "threads: the server has as many");

    const AuthoredGraph plain = graph("server_inputs (without)", kServerInputGraph);
    const AuthoredGraph with = graph("server_inputs", std::string(kServerInputGraph) + kServerInputsSet);
    const ServerProgram moved = alone(with);
    check(moved.gaps.empty() && has(moved.json, "\"userid\":{\"x\":") && has(moved.json, "\"hold\":{\"b\":true}"), "server_inputs: both reach the server's program");
    const Edit wired = connect_data(with, c, 5, "result", 2, "userid"), held = set_literal(plain, c, 3, "hold", Literal{PinType::Bool, 1, {}});
    check(wired.graph && held.graph && parse_graph(serialize(with)).value() == with, "server_inputs: one can be wired, one set, and both are saved");
    const auto game = generate(plain, c, model::Document{}, "server_inputs"), sent = generate(with, c, model::Document{}, "server_inputs");
    check(game.ok() && sent.ok() && game.value().cpp == sent.value().cpp,"server_inputs: the game's own script is the same without them");

    const ServerProgram misleading = alone(graph("misleading", kMisleading));
    check(misleading.gaps.empty() && misleading.needs == std::vector<std::string>{"R15NetEnableFriendlyFireNode", "R15NetSetLobbyOwnerIntNode"},
          "misleading: a step goes to the server for what it does, not for a word in its name");
    check(misleading.notes.size() == 1 && misleading.notes[0].node.node_hash() == 4, "misleading: only what a server can't do yet is told");

    std::printf("%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
