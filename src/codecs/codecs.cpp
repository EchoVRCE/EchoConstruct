#include <echo/codecs/module.hpp>

#include <echo/foundation/module.hpp>
#include <echo/spec-registry/module.hpp>
#include <echo/document-model/module.hpp>

#include <codec_bytes/byte_reader.hpp>

namespace echo::modules {

const char* codecs() {
    (void)foundation();
    (void)spec_registry();
    (void)document_model();
    const codec_bytes::ByteReader reader(nullptr, 0);
    (void)reader.remaining();
    return "codecs";
}

}  // namespace echo::modules
