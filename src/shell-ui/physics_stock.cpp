#include <ui/physics_stock.hpp>

#include <echo/foundation/data_overlay.hpp>

#include <cstdio>
#include <set>
#include <unordered_map>

#include <echo/codecs/cr_table.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::ui {

namespace physics = model::physics;

namespace {

// The level's own file, by its plaintext name or "0x" + its hash, from a Quest level's stage when one lies over the corpus.
std::optional<std::vector<u8>> stock_table_bytes(const std::filesystem::path& corpus, std::string_view type_name,
                                                 std::string_view level_name) {
    const std::filesystem::path path = data_file(corpus, type_name, level_name, static_cast<u64>(rad_hash(level_name)));
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return std::nullopt;
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) return std::nullopt;
    return std::move(bytes.value());
}

}  // namespace

PhysicsStock PhysicsStock::load(const std::filesystem::path& corpus, std::string_view level_name) {
    PhysicsStock stock;
    if (corpus.empty() || level_name.empty()) return stock;

    std::set<std::string_view> types;
    for (const physics::KnobSpec& s : physics::knob_specs()) types.insert(s.type_name);

    // Each stock owner as an actor holding only its physics rows, so the Document's own reads apply.
    std::unordered_map<u64, model::Actor> owners;
    for (std::string_view type_name : types) {
        const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name(type_name));
        if (layout == nullptr) continue;
        const std::optional<std::vector<u8>> bytes = stock_table_bytes(corpus, layout->type_name, level_name);
        if (!bytes) continue;
        Result<codecs::CrTable> table = codecs::decode_cr_table(*layout, *bytes);
        if (!table.has_value()) continue;
        for (codecs::ComponentRecord& record : table.value().records) {
            model::Actor& owner = owners[static_cast<u64>(record.owner)];
            model::ComponentInstance row;
            row.system = registry::system_key_of(*layout);
            row.instance_name = record.instance_name;
            row.fields = std::move(record.fields);
            owner.components.push_back(std::move(row));
        }
    }
    for (const auto& [nodeid, owner] : owners) {
        for (const physics::KnobSpec& s : physics::knob_specs()) {
            if (const std::optional<f32> v = physics::knob_value(owner, s.knob)) stock.values_[{nodeid, s.knob}] = *v;
        }
    }
    return stock;
}

std::optional<f32> PhysicsStock::value(ActorNameHash nodeid, physics::Knob knob) const {
    const auto it = values_.find({static_cast<u64>(nodeid), knob});
    return it == values_.end() ? std::nullopt : std::optional<f32>(it->second);
}

}  // namespace echo::ui
