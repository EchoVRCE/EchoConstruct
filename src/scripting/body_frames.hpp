#pragma once
// The data-edge analyser's frame model (data_edges.cpp), for the operator lift: which node port a
// frame byte holds at an instruction, the frame maps' locals, and PDB struct layouts.
#include <echo/scripting/script_module.hpp>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace echo::script {

struct StructMember {
    std::string name;
    std::string tname;
    i64         size{};
};

class BodyFrames {
public:
    explicit BodyFrames(const ScriptModule&);
    ~BodyFrames();
    BodyFrames(const BodyFrames&) = delete;
    BodyFrames& operator=(const BodyFrames&) = delete;

    struct Analysis {
        std::string err;            // empty when the body was analysed
        bool        buffer_return{}; // returns an aggregate through the hidden buffer in rcx
        i64         frame_top{};    // bytes the prologue allocates: rsp's offset from the frame base
    };
    // Analyses one body; place() then answers for that body.
    Analysis analyse(const std::string& proc);

    struct Place {
        std::string                node;    // the local's alias (node_<hex>)
        std::string                cls;     // its class
        std::optional<std::string> member;
        i64                        delta{}; // offset within the member (or the local, with no member)
    };
    std::optional<Place> place(i64 off, u32 addr);

    struct Local {
        std::string name;
        std::string tname;
        i64         size{};
        bool        has_members{};
    };
    const std::vector<Local>* locals(const std::string& proc) const;
    // Every frame map's procedure, sorted.
    std::vector<std::string> framed_procs() const;

    const std::map<i64, StructMember>& struct_map(const std::string& name);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace echo::script
