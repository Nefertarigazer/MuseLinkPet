#include "muselink/common/json.h"
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace muselink {
namespace {
// RFC 3629 excludes overlong encodings, surrogate code points and values above U+10FFFF.
size_t width(std::string_view s, size_t i) {
    unsigned char c=s[i];
    if(c<0x80) return 1;
    size_t n=c<0xc2 ? 0 : c<0xe0 ? 2 : c<0xf0 ? 3 : c<=0xf4 ? 4 : 0;
    if(!n || n>s.size()-i) throw std::runtime_error("invalid_utf8");
    unsigned char second=s[i+1];
    if((c==0xe0 && second<0xa0)||(c==0xed && second>=0xa0)||
       (c==0xf0 && second<0x90)||(c==0xf4 && second>=0x90)) throw std::runtime_error("invalid_utf8");
    for(size_t j=1;j<n;++j) if((static_cast<unsigned char>(s[i+j])&0xc0)!=0x80) throw std::runtime_error("invalid_utf8");
    return n;
}
void append_codepoint(std::string& s, unsigned v) {
    if(v<128) { s+=static_cast<char>(v); return; }
    unsigned n=v<0x800 ? 2 : v<0x10000 ? 3 : 4;
    s+=static_cast<char>((n==2 ? 0xc0 : n==3 ? 0xe0 : 0xf0) | (v>>(6*(n-1))));
    while(--n) s+=static_cast<char>(0x80|((v>>(6*(n-1)))&63));
}
class Parser {
public:
    Parser(std::string_view s,size_t depth):s_(s),limit_(depth) {}
    Json parse() {
        Json v=value(0); whitespace();
        if(i_!=s_.size()) fail();
        return v;
    }
private:
    std::string_view s_;
    size_t limit_,i_=0;
    [[noreturn]] static void fail() { throw std::runtime_error("invalid_json"); }
    char peek() const { return i_<s_.size() ? s_[i_] : '\0'; }
    bool take(char c) { if(i_<s_.size() && s_[i_]==c){++i_;return true;} return false; }
    void whitespace() { while(peek()==' '||peek()=='\t'||peek()=='\r'||peek()=='\n') ++i_; }
    unsigned unit() {
        if(s_.size()-i_<4) fail();
        unsigned v=0;
        for(int j=0;j<4;++j) {
            char c=s_[i_++]; v*=16;
            if(c>='0'&&c<='9') v+=c-'0';
            else if(c>='a'&&c<='f') v+=10+c-'a';
            else if(c>='A'&&c<='F') v+=10+c-'A';
            else fail();
        }
        return v;
    }
    std::string string() {
        if(!take('"')) fail();
        std::string out;
        while(i_<s_.size()) {
            if(take('"')) return out;
            if(static_cast<unsigned char>(peek())<32) fail();
            if(!take('\\')) { auto n=width(s_,i_); out.append(s_.substr(i_,n)); i_+=n; continue; }
            if(i_==s_.size()) fail();
            switch(char c=s_[i_++]) {
            case '"':case '\\':case '/':out+=c;break;
            case 'b':out+='\b';break; case 'f':out+='\f';break; case 'n':out+='\n';break;
            case 'r':out+='\r';break; case 't':out+='\t';break;
            case 'u': {
                unsigned v=unit();
                if(v>=0xd800 && v<=0xdbff) {
                    if(!take('\\') || !take('u')) fail();
                    auto low=unit(); if(low<0xdc00 || low>0xdfff) fail();
                    v=0x10000+((v-0xd800)<<10)+(low-0xdc00);
                } else if(v>=0xdc00 && v<=0xdfff) fail();
                append_codepoint(out,v); break;
            }
            default:fail();
            }
        }
        fail();
    }
    bool digit() const { return peek()>='0' && peek()<='9'; }
    Json number() {
        size_t start=i_; take('-');
        if(!take('0')) { if(!digit()) fail(); while(digit()) ++i_; }
        bool real=false;
        if(take('.')) { real=true; if(!digit()) fail(); while(digit()) ++i_; }
        if(take('e')||take('E')) {
            real=true; if(!take('+')) take('-');
            if(!digit()) fail();
            while(digit()) ++i_;
        }
        auto first=s_.data()+start, last=s_.data()+i_;
        if(!real) {
            int64_t v=0; if(std::from_chars(first,last,v).ec!=std::errc{}) fail();
            return v;
        }
        double v=0;
        if(std::from_chars(first,last,v).ec!=std::errc{} || !std::isfinite(v)) fail();
        return v;
    }
    Json value(size_t depth) {
        if(depth>limit_) throw std::runtime_error("max_depth");
        whitespace();
        if(take('{')) {
            Obj obj; whitespace();
            if(take('}')) return obj;
            do {
                whitespace(); auto key=string(); whitespace(); if(!take(':')) fail();
                if(obj.count(key)) throw std::runtime_error("duplicate_key");
                obj.emplace(std::move(key),value(depth+1)); whitespace();
            } while(take(','));
            if(!take('}')) fail();
            return obj;
        }
        if(take('[')) {
            Arr a; whitespace(); if(take(']')) return a;
            do { a.emplace_back(value(depth+1)); whitespace(); } while(take(','));
            if(!take(']')) fail();
            return a;
        }
        if(peek()=='"') return string();
        for(auto word: {"true","false","null"}) {
            std::string_view w(word);
            if(s_.substr(i_,w.size())==w) {
                i_+=w.size(); if(w=="null") return nullptr;
                return w=="true";
            }
        }
        return number();
    }
};
void quote(std::string& out,std::string_view s) {
    constexpr char hex[]="0123456789abcdef";
    out+='"';
    for(size_t i=0;i<s.size();) {
        unsigned char c=s[i];
        switch(c) {
        case '"':out+="\\\"";break; case '\\':out+="\\\\";break;
        case '\b':out+="\\b";break; case '\f':out+="\\f";break; case '\n':out+="\\n";break;
        case '\r':out+="\\r";break; case '\t':out+="\\t";break;
        default:
            if(c<32) {out+="\\u00";out+=hex[c>>4];out+=hex[c&15];}
            else { auto n=width(s,i); out.append(s.substr(i,n)); i+=n; continue; }
        }
        ++i;
    }
    out+='"';
}
std::string real_string(double v) {
    char buffer[64];
    auto end=std::to_chars(buffer,buffer+sizeof(buffer),v,std::chars_format::scientific).ptr;
    std::string s(buffer,end);
    auto e=s.find('e'); int exp=std::stoi(s.substr(e+1));
    if(exp<-4 || exp>=16) return s;
    std::string sign=std::signbit(v) ? "-" : "";
    auto digits=s.substr(sign.size(),e-sign.size());
    if(digits.size()>1) digits.erase(1,1);
    int point=exp+1;
    if(point<=0) return sign+"0."+std::string(static_cast<size_t>(-point),'0')+digits;
    if(static_cast<size_t>(point)>=digits.size())
        return sign+digits+std::string(static_cast<size_t>(point)-digits.size(),'0')+".0";
    return sign+digits.substr(0,point)+"."+digits.substr(point);
}
void dump(std::string& out,const Json& v) {
    if(v.IsObject()) {
        out+='{';
        bool comma=false;
        for(const auto& [k,x]:v.Fields()) { if(comma) out+=','; comma=true; quote(out,k);out+=':';dump(out,x); }
        out+='}';
    } else if(v.IsArray()) {
        out+='['; bool comma=false;
        for(const auto& x:v.Items()) { if(comma) out+=',';comma=true;dump(out,x); }
        out+=']';
    } else if(v.IsString()) quote(out,v.String());
    else if(v.IsInt()) out+=std::to_string(v.Int());
    else if(v.IsDouble()) out+=real_string(v.Number());
    else if(v.IsBool()) out+=v.Bool() ? "true" : "false";
    else out+="null";
}
}
JsonValue::JsonValue(double v):data_(v) { if(!std::isfinite(v)) throw std::invalid_argument("nonfinite"); }
const Json& JsonValue::Get(std::string_view key) const {
    if(IsObject()) { auto it=Fields().find(key); if(it!=Fields().end()) return it->second; }
    static const Json missing;
    return missing;
}
std::string JsonValue::DumpCanonical() const { std::string out; dump(out,*this); return out; }
Result<Json> ParseJsonStrict(std::string_view input,size_t depth) {
    if(input.substr(0,3)=="\xef\xbb\xbf") input.remove_prefix(3);
    try { return Parser(input,depth).parse(); } catch(const std::runtime_error& e){ return Status::Error(e.what()); }
}
size_t Utf8Length(std::string_view text) {
    size_t count=0;
    for(size_t i=0;i<text.size();i+=width(text,i)) ++count;
    return count;
}
std::string Utf8Clip(std::string_view text,size_t chars,size_t bytes) {
    size_t i=0;
    while(i<text.size() && chars && i<bytes) { auto n=width(text,i); if(n>bytes-i) break; i+=n; --chars; }
    return std::string(text.substr(0,i));
}
} // namespace muselink
