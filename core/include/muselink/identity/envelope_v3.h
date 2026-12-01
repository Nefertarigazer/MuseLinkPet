#pragma once
#include "muselink/common/fs_atomic.h"
#include "muselink/common/json.h"
#include <functional>

namespace muselink::identity {
inline constexpr std::string_view kReqDomain = "muselink-req-v3\n";
inline constexpr std::string_view kReplyDomain = "muselink-reply-v3\n";
inline constexpr std::string_view kSealDomain = "muselink-seal-v1\n";
class IdentityError : public std::runtime_error {
  public:
    explicit IdentityError(std::string code) : std::runtime_error(code), code_(std::move(code)) {}
    const std::string &Code() const { return code_; }

  private:
    std::string code_;
};
bool IsValidAgentId(std::string_view text);
bool IsValidReqId(std::string_view text);
bool IsValidType(std::string_view text);
bool IsValidGrantId(std::string_view text);
std::optional<std::string_view> ParseKeyId(std::string_view text);
std::string CurrentType(std::string value);

enum class EnvelopeKind { kLegacy, kEnroll, kV3 };
struct Envelope {
    EnvelopeKind kind;
    Json outer;
};
struct VerifiedRequest {
    std::string agent_id, key_id, req_id;
    Json inner;
    std::string digest;
};
using KeyLookup = std::function<std::string(const std::string &, const std::string &)>;
struct Freshness {
    int64_t max_age_s, max_future_s;
};

Envelope ParseEnvelope(std::string_view raw, std::string_view file_req_id);
std::string ReadEnvelopeFile(const fs::path &path, size_t max_bytes);
VerifiedRequest VerifyRequest(const Json &outer, const KeyLookup &lookup, double now,
                              Freshness freshness, bool check_freshness = true);
Json ParseEnroll(const Json &outer, double now, Freshness freshness);
Json WorkerRequest(const VerifiedRequest &request, const Json &tier);
Json SignReplyEnvelope(const std::string &agent, const std::string &key_id, std::string_view key,
                       const Json &draft);
Json VerifyReplyEnvelope(const Json &outer, std::string_view key, std::string_view req_id,
                         std::string_view agent, int64_t seq);
size_t VerifyVectors(const fs::path &vectors);
} // namespace muselink::identity
