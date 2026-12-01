#include "muselink/common/crypto.h"
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <climits>
#include <cctype>

namespace muselink {
namespace {
const unsigned char* bytes(std::string_view s) { return reinterpret_cast<const unsigned char*>(s.data()); }
std::string hex(std::string_view s) {
    constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(s.size()*2);
    for (unsigned char c : s) { out += digits[c >> 4]; out += digits[c & 15]; }
    return out;
}
}
std::string Sha256Hex(std::string_view data) {
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len=0;
    if (!EVP_Digest(data.data(), data.size(), out, &len, EVP_sha256(), nullptr))
        throw std::runtime_error("SHA256 unavailable");
    return hex({reinterpret_cast<char*>(out), len});
}
std::string HmacSha256Raw(std::string_view key, std::string_view domain, std::string_view text) {
    std::string message(domain);
    message.append(text);
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len=0;
    if (key.size()>INT_MAX || !HMAC(EVP_sha256(), key.empty() ? "" : key.data(), static_cast<int>(key.size()),
            bytes(message), message.size(), out, &len)) throw std::runtime_error("HMAC unavailable");
    return {reinterpret_cast<char*>(out),len};
}
std::string Base64Encode(std::string_view raw) {
    if (raw.empty()) return {};
    if (raw.size()>INT_MAX/2) throw std::length_error("base64 input too long");
    std::string out(4*((raw.size()+2)/3)+1,'\0');
    auto n=EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()),bytes(raw),static_cast<int>(raw.size()));
    out.resize(static_cast<size_t>(n));
    return out;
}
Result<std::string> Base64DecodeStrict(std::string_view s, std::optional<size_t> expected) {
    const auto bad=Status::Error("bad_encoding");
    if (s.empty() || s.size()%4 || s.size()>INT_MAX) return bad;
    size_t padding=(s.back()=='=')+(s[s.size()-2]=='=');
    for(size_t i=0;i<s.size();++i) {
        char c=s[i];
        if (i>=s.size()-padding ? c!='=' : !((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='+'||c=='/')) return bad;
    }
    std::string out(s.size()/4*3,'\0');
    int n=EVP_DecodeBlock(reinterpret_cast<unsigned char*>(out.data()),bytes(s),static_cast<int>(s.size()));
    if (n<0 || static_cast<size_t>(n)<padding) return bad;
    out.resize(static_cast<size_t>(n)-padding);
    if (expected && out.size()!=*expected) return bad;
    return out;
}
std::string HmacSha256Base64(std::string_view key, std::string_view domain, std::string_view text) {
    return Base64Encode(HmacSha256Raw(key,domain,text));
}
bool ConstantTimeEquals(std::string_view a,std::string_view b) noexcept {
    return a.size()==b.size() && (a.empty() || CRYPTO_memcmp(a.data(),b.data(),a.size())==0);
}
Result<std::string> RandomBytes(size_t n) {
    if(n>INT_MAX) return Status::Error("random_size");
    std::string out(n,'\0');
    if(n && RAND_bytes(reinterpret_cast<unsigned char*>(out.data()),static_cast<int>(n))!=1) return Status::Error("random_failed");
    return out;
}
Result<std::string> RandomHex(size_t n) {
    auto r=RandomBytes(n);
    if(!r) return r.status;
    return hex(*r.value);
}
} // namespace muselink
