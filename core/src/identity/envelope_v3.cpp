#include "muselink/identity/envelope_v3.h"
#include "muselink/common/crypto.h"
#include <algorithm>
#include <set>

namespace muselink::identity {
namespace {
constexpr int kProtocol = 3;
constexpr auto kAlgorithm = "HMAC-SHA256";
using Keys = std::set<std::string, std::less<>>;
const Keys request_fields{"v", "req_id", "agent_id", "signed", "auth"};
const Keys auth_fields{"alg", "key_id", "sig"};
const Keys inner_required{"req_id", "agent_id", "ts", "type", "text", "payload", "reply_protocol"};
const Keys inner_optional{"created_at", "grant_id", "thread_id", "reply_to", "client"};
const Keys client_fields{"display_name", "product", "model", "host", "session_id"};
const Keys reply_fields{"v", "req_id", "seq", "agent_id", "signed", "auth"};
const Keys reply_inner_fields{"req_id",     "seq",  "agent_id",       "final", "status",
                              "replied_at", "from", "reply_protocol", "text"};
const Keys reserved{"muse",    "user",      "system", "admin", "root", "legacy",
                    "unknown", "anonymous", "all",    "any",   "none"};

bool HasKeys(const Json &value, const Keys &required, const Keys &optional = {}) {
    if (!value.IsObject())
        return false;
    for (const auto &key : required)
        if (!value.Has(key))
            return false;
    for (const auto &field : value.Fields())
        if (!required.count(field.first) && !optional.count(field.first))
            return false;
    return true;
}
bool Lower(char c) { return c >= 'a' && c <= 'z'; }
bool Alpha(char c) { return Lower(c) || (c >= 'A' && c <= 'Z'); }
bool Digit(char c) { return c >= '0' && c <= '9'; }
bool AgentShape(std::string_view text) {
    return text.size() >= 2 && text.size() <= 32 && Lower(text.front()) &&
           std::all_of(text.begin() + 1, text.end(),
                       [](char c) { return Lower(c) || Digit(c) || c == '-'; });
}
bool Version(const Json &value) { return value.IsInt() && value.Int() == kProtocol; }
void CheckFreshness(int64_t ts, double now, Freshness freshness) {
    const auto delta = now - static_cast<double>(ts);
    if (delta > static_cast<double>(freshness.max_age_s))
        throw IdentityError("stale");
    if (-delta > static_cast<double>(freshness.max_future_s))
        throw IdentityError("future");
}
Json SignedJson(std::string_view signed_text) {
    // The file may carry a BOM. The authenticated inner string follows the
    // protocol parser's text rules and begins directly with JSON.
    auto parsed = ParseJsonStrict(signed_text);
    if (signed_text.substr(0, 3) == "\xef\xbb\xbf" || !parsed)
        throw IdentityError("bad_inner");
    return parsed.Take();
}
Json RequestInner(std::string_view signed_text) {
    auto inner = SignedJson(signed_text);
    if (!HasKeys(inner, inner_required, inner_optional) || !inner.Get("req_id").IsString() ||
        !inner.Get("agent_id").IsString() || !inner.Get("ts").IsInt() ||
        !IsValidType(inner.Get("type").String()) || !inner.Get("text").IsString() ||
        !inner.Get("payload").IsObject() || !Version(inner.Get("reply_protocol")) ||
        (!inner.Get("grant_id").IsNull() && !IsValidGrantId(inner.Get("grant_id").String())))
        throw IdentityError("bad_inner");
    for (auto field : {"created_at", "thread_id", "reply_to"})
        if (inner.Has(field) && !inner.Get(field).IsString())
            throw IdentityError("bad_inner");
    if (inner.Has("client")) {
        const auto &client = inner.Get("client");
        if (!HasKeys(client, {}, client_fields))
            throw IdentityError("bad_inner");
        for (const auto &item : client.Fields())
            if (!item.second.IsString() || Utf8Length(item.second.String()) > 200)
                throw IdentityError("bad_inner");
    }
    return inner;
}
bool ReplyInner(const Json &inner) {
    return HasKeys(inner, reply_inner_fields) && inner.Get("req_id").IsString() &&
           inner.Get("agent_id").IsString() && inner.Get("seq").IsInt() && inner.Get("final").IsBool() &&
           inner.Get("status").IsString() && inner.Get("replied_at").IsString() &&
           inner.Get("from").String() == "muse" && Version(inner.Get("reply_protocol")) &&
           inner.Get("text").IsString();
}
std::pair<std::string, std::string> Auth(const Json &outer) {
    const auto &auth = outer.Get("auth");
    if (!HasKeys(auth, auth_fields))
        throw IdentityError("bad_outer");
    if (auth.Get("alg").String() != kAlgorithm)
        throw IdentityError("bad_alg");
    auto key_id = auth.Get("key_id").String();
    const auto owner = ParseKeyId(key_id);
    if (!owner || *owner != outer.Get("agent_id").String())
        throw IdentityError("bad_key_id");
    auto signature = Base64DecodeStrict(auth.Get("sig").String(), 32);
    if (!signature)
        throw IdentityError("bad_encoding");
    return {std::move(key_id), signature.Take()};
}
} // namespace

bool IsValidAgentId(std::string_view text) { return AgentShape(text) && !reserved.count(text); }
bool IsValidReqId(std::string_view text) {
    return text.size() >= 3 && text.size() <= 96 && (Alpha(text.front()) || Digit(text.front())) &&
           std::all_of(text.begin() + 1, text.end(),
                       [](char c) { return Alpha(c) || Digit(c) || c == '_' || c == '-'; });
}
bool IsValidType(std::string_view text) {
    return !text.empty() && text.size() <= 40 && std::all_of(text.begin(), text.end(), [](char c) {
        return Lower(c) || Digit(c) || c == '-';
    });
}
bool IsValidGrantId(std::string_view text) {
    return text.size() == 14 && text.substr(0, 2) == "g-" &&
           std::all_of(text.begin() + 2, text.end(),
                       [](char c) { return Digit(c) || (c >= 'a' && c <= 'f'); });
}
std::optional<std::string_view> ParseKeyId(std::string_view text) {
    const auto sep = text.find('#');
    if (sep == text.npos)
        return std::nullopt;
    const auto owner = text.substr(0, sep), number = text.substr(sep + 1);
    if (!AgentShape(owner) || number.empty() || number.size() > 6 || number.front() == '0' ||
        !std::all_of(number.begin(), number.end(), Digit))
        return std::nullopt;
    return owner;
}
std::string CurrentType(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n\f\v");
    if (first == value.npos)
        return {};
    value = value.substr(first, value.find_last_not_of(" \t\r\n\f\v") - first + 1);
    for (auto &c : value)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + 32);
    return value == "publish-voicebridge" ? "publish-release" : value;
}
Envelope ParseEnvelope(std::string_view raw, std::string_view file_req_id) {
    auto parsed = ParseJsonStrict(raw);
    if (!parsed || !parsed.value->IsObject())
        throw IdentityError("unparsable");
    auto outer = parsed.Take();
    const auto req_id = outer.Get("req_id").String();
    if (!outer.Has("v")) {
        if (!IsValidReqId(req_id) || req_id != file_req_id)
            throw IdentityError("id_mismatch");
        return {EnvelopeKind::kLegacy, std::move(outer)};
    }
    if (!Version(outer.Get("v")) || !HasKeys(outer, request_fields) || !IsValidReqId(req_id) ||
        !outer.Get("agent_id").IsString() || !outer.Get("signed").IsString() ||
        (!outer.Get("auth").IsNull() && !outer.Get("auth").IsObject()))
        throw IdentityError("bad_outer");
    if (req_id != file_req_id)
        throw IdentityError("id_mismatch");
    const auto kind = outer.Get("auth").IsNull() ? EnvelopeKind::kEnroll : EnvelopeKind::kV3;
    return {kind, std::move(outer)};
}
std::string ReadEnvelopeFile(const fs::path &path, size_t max_bytes) {
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(path, error)))
        throw IdentityError("unparsable");
    const auto count = fs::file_size(path, error);
    if (error)
        throw IdentityError("unparsable");
    if (count > max_bytes)
        throw IdentityError("oversize");
    try {
        return ReadFile(path, max_bytes);
    } catch (const std::runtime_error &e) {
        throw IdentityError(std::string_view(e.what()) == "oversize" ? "oversize" : "unparsable");
    }
}
VerifiedRequest VerifyRequest(const Json &outer, const KeyLookup &lookup, double now,
                              Freshness freshness, bool check_freshness) {
    const auto [key_id, sig] = Auth(outer);
    const auto agent_id = outer.Get("agent_id").String();
    const auto key = lookup(agent_id, key_id);
    if (key.size() != 32)
        throw IdentityError("registry_tampered");
    const auto signed_text = outer.Get("signed").String();
    if (!outer.Get("signed").IsString() ||
        !ConstantTimeEquals(sig, HmacSha256Raw(key, kReqDomain, signed_text)))
        throw IdentityError("bad_signature");
    auto inner = RequestInner(signed_text);
    const auto req_id = outer.Get("req_id").String();
    if (inner.Get("req_id").String() != req_id || inner.Get("agent_id").String() != agent_id)
        throw IdentityError("id_mismatch");
    if (check_freshness)
        CheckFreshness(inner.Get("ts").Int(), now, freshness);
    return {agent_id, key_id, req_id, std::move(inner), Sha256Hex(signed_text)};
}
Json ParseEnroll(const Json &outer, double now, Freshness freshness) {
    if (!outer.Get("auth").IsNull())
        throw IdentityError("unsigned");
    auto inner = RequestInner(outer.Get("signed").String());
    if (inner.Get("type").String() != "enroll")
        throw IdentityError("unsigned");
    if (!(inner.Get("agent_id") == outer.Get("agent_id")) ||
        !(inner.Get("req_id") == outer.Get("req_id")))
        throw IdentityError("id_mismatch");
    if (!IsValidAgentId(inner.Get("agent_id").String()))
        throw IdentityError("bad_agent_id");
    CheckFreshness(inner.Get("ts").Int(), now, freshness);
    return inner;
}
Json WorkerRequest(const VerifiedRequest &req, const Json &tier) {
    return Obj{
        {"req_id", req.req_id},
        {"created_at", req.inner.Get("created_at").String()},
        {"from", req.agent_id},
        {"type", CurrentType(req.inner.Get("type").String())},
        {"text", req.inner.Get("text")},
        {"payload", req.inner.Get("payload")},
        {"reply_protocol", kProtocol},
        {"thread_id", req.inner.Get("thread_id")},
        {"reply_to", req.inner.Get("reply_to")},
        {"grant_id", req.inner.Get("grant_id")},
        {"auth",
         Obj{{"verified", true}, {"agent_id", req.agent_id}, {"key_id", req.key_id}, {"tier", tier}}}};
}
Json SignReplyEnvelope(const std::string &agent, const std::string &key_id, std::string_view key,
                       const Json &inner) {
    if (!ReplyInner(inner) || !IsValidReqId(inner.Get("req_id").String()) ||
        inner.Get("agent_id").String() != agent)
        throw IdentityError("bad_inner");
    const auto signed_text = inner.DumpCanonical();
    return Obj{{"v", kProtocol},
               {"req_id", inner.Get("req_id")},
               {"seq", inner.Get("seq")},
               {"agent_id", agent},
               {"signed", signed_text},
               {"auth", Obj{{"alg", kAlgorithm},
                            {"key_id", key_id},
                            {"sig", HmacSha256Base64(key, kReplyDomain, signed_text)}}}};
}
Json VerifyReplyEnvelope(const Json &outer, std::string_view key, std::string_view req_id,
                         std::string_view agent, int64_t seq) {
    if (!HasKeys(outer, reply_fields) || !Version(outer.Get("v")) || !outer.Get("req_id").IsString() ||
        !outer.Get("seq").IsInt() || !outer.Get("agent_id").IsString() ||
        !outer.Get("signed").IsString())
        throw IdentityError("bad_outer");
    const auto signature = Auth(outer).second;
    auto signed_text = outer.Get("signed").String();
    if (!ConstantTimeEquals(signature, HmacSha256Raw(key, kReplyDomain, signed_text)))
        throw IdentityError("bad_signature");
    auto inner = SignedJson(signed_text);
    if (!ReplyInner(inner))
        throw IdentityError("bad_inner");
    for (auto field : {"req_id", "agent_id", "seq"})
        if (!(inner.Get(field) == outer.Get(field)))
            throw IdentityError("id_mismatch");
    if (inner.Get("req_id").String() != req_id || inner.Get("agent_id").String() != agent ||
        inner.Get("seq").Int() != seq)
        throw IdentityError("id_mismatch");
    return inner;
}
size_t VerifyVectors(const fs::path &path) {
    auto vectors = ParseJsonStrict(ReadFile(path)).Take();
    const auto key = Base64DecodeStrict(vectors.Get("key_b64").String(), 32).Take();
    const auto &cases = vectors.Get("cases").Items();
    if (cases.size() != 4)
        throw IdentityError("vectors");
    for (const auto &sample : cases) {
        if (!ConstantTimeEquals(
                HmacSha256Base64(key, sample.Get("domain").String(), sample.Get("signed").String()),
                sample.Get("sig_b64").String()))
            throw IdentityError("vector_mismatch");
    }
    const auto &envelope = vectors.Get("envelope_example");
    const auto outer = ParseEnvelope(envelope.DumpCanonical(), envelope.Get("req_id").String());
    VerifyRequest(
        outer.outer, [&](const std::string &, const std::string &) { return key; }, 0, {0, 0}, false);
    return cases.size() + 1;
}
} // namespace muselink::identity
