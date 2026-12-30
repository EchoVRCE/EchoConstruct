#pragma once
// S4P: one script constant edit as the journal and the snapshot store it.
#include <echo/document-model/document.hpp>
#include "bytes.hpp"

namespace echo::persist {

inline void write_script_const(ByteWriter& w, const model::ScriptConstEdit& e) {
    w.u64v(e.asset);
    w.str(e.node);
    w.str(e.port);
    w.u64v(e.new_bits);
    w.blob(e.site);
}

// False on a truncated row, or one without a node, a port or a site.
inline bool read_script_const(ByteReader& r, model::ScriptConstEdit& e) {
    e.asset = r.u64v();
    e.node = r.str();
    e.port = r.str();
    e.new_bits = r.u64v();
    e.site = r.blob();
    return r.ok() && !e.node.empty() && !e.port.empty() && !e.site.empty();
}

}  // namespace echo::persist
