#pragma once
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// AWS Signature Version 4 for S3 (CDN_UPLOAD_DESIGN §5.2). Pure: no I/O, no clock.
namespace echo::publish {

struct SigV4Input { std::string method, host, canonical_uri; std::vector<std::pair<std::string,std::string>> query;
                    std::vector<std::pair<std::string,std::string>> headers;   // all signed; lowercased+trimmed inside
                    std::string payload_sha256_hex, amz_date /*YYYYMMDDTHHMMSSZ*/, region, service = "s3"; };
struct SigV4Output { std::string canonical_request, string_to_sign, signature_hex, authorization; };
// Signed headers always include host, x-amz-date, x-amz-content-sha256, and every header sent except User-Agent
// (Content-MD5 and x-amz-checksum-sha256 included, Rev 2a).
SigV4Output sigv4_sign(const SigV4Input&, std::string_view access_key_id, std::string_view secret);
std::string sigv4_uri_encode(std::string_view, bool keep_slash);   // RFC 3986 unreserved; S3: no double-encoding of the path

}  // namespace echo::publish
