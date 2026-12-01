#include "muselink/common/fs_atomic.h"
#include "muselink/common/crypto.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace muselink {
using namespace std::chrono;
namespace {
#ifdef _WIN32
struct HandleTraits {
    using Type=HANDLE; static HANDLE invalid(){return INVALID_HANDLE_VALUE;}
    static void close(HANDLE h){CloseHandle(h);}
};
using Native=UniqueResource<HandleTraits>;
struct LocalFreeDeleter { void operator()(void* p) const { LocalFree(p); } };
using Local=std::unique_ptr<void,LocalFreeDeleter>;
Local private_descriptor() {
    HANDLE t;
    if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&t)) throw std::runtime_error("OpenProcessToken");
    Native token(t);
    DWORD len=0;
    GetTokenInformation(t,TokenUser,nullptr,0,&len);
    std::vector<unsigned char> buffer(len);
    if(!GetTokenInformation(t,TokenUser,buffer.data(),len,&len)) throw std::runtime_error("GetTokenInformation");
    wchar_t* sid=nullptr;
    if(!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid,&sid)) throw std::runtime_error("SID");
    Local who(sid);
    auto sddl=std::wstring(L"D:P(A;;FA;;;SY)(A;;FA;;;")+sid+L")";
    PSECURITY_DESCRIPTOR sd=nullptr;
    if(!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(),SDDL_REVISION_1,&sd,nullptr)) throw std::runtime_error("DACL");
    return Local(sd);
}
#else
struct FdTraits {
    using Type=int; static int invalid(){return -1;}
    static void close(int fd){::close(fd);}
};
using Native=UniqueResource<FdTraits>;
#endif
}
#ifdef _WIN32
std::wstring Wide(std::string_view s) {
    if(s.empty()) return {};
    int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),static_cast<int>(s.size()),nullptr,0);
    if(n<=0) throw std::runtime_error("invalid_utf8");
    std::wstring dest(static_cast<size_t>(n),0);
    if(!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),static_cast<int>(s.size()),dest.data(),n)) throw std::runtime_error("invalid_utf8");
    return dest;
}
#endif
struct FileLock::Impl { fs::path path; Native file; bool held=false; };
FileLock::FileLock(fs::path path):impl_(std::make_unique<Impl>()){ impl_->path=std::move(path); }
FileLock::~FileLock()=default;
bool FileLock::TryLock(int64_t timeout_ms) {
    auto& lock=*impl_;
    if(lock.held) return true;
#ifdef _WIN32
    lock.file.reset(CreateFileW(lock.path.c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr));
#else
    lock.file.reset(open(lock.path.c_str(),O_CREAT|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600));
#endif
    if(!lock.file) throw std::runtime_error("cannot open lock "+lock.path.u8string());
    auto until=steady_clock::now()+milliseconds(timeout_ms);
    do {
#ifdef _WIN32
        OVERLAPPED ov{};
        if(LockFileEx(lock.file.get(),LOCKFILE_EXCLUSIVE_LOCK|LOCKFILE_FAIL_IMMEDIATELY,0,1,0,&ov)) return lock.held=true;
        if(GetLastError()!=ERROR_LOCK_VIOLATION) throw std::runtime_error("LockFileEx");
#else
        if(flock(lock.file.get(),LOCK_EX|LOCK_NB)==0) return lock.held=true;
        if(errno!=EWOULDBLOCK && errno!=EINTR) throw std::runtime_error("flock");
#endif
        if(steady_clock::now()>=until) break;
        std::this_thread::sleep_for(milliseconds(10));
    } while(true);
    lock.file.reset(); return false;
}
Status SyncDir(const fs::path& dir) {
#ifndef _WIN32
    Native fd(open(dir.empty()?".":dir.c_str(),O_DIRECTORY|O_RDONLY|O_CLOEXEC));
    if(!fd || fsync(fd.get())!=0) return Status::Error("fsync_dir",dir.u8string());
#else
    (void)dir; // MoveFileExW uses WRITE_THROUGH.
#endif
    return {};
}
Status MoveDurable(const fs::path& src,const fs::path& dst) {
#ifdef _WIN32
    if(!MoveFileExW(src.c_str(),dst.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) return Status::Error("rename",std::to_string(GetLastError()));
#else
    if(::rename(src.c_str(),dst.c_str())) return Status::Error("rename",dst.u8string());
    auto status=SyncDir(dst.parent_path());
    if(!status.ok) return status;
    if(src.parent_path()!=dst.parent_path()) return SyncDir(src.parent_path());
#endif
    return {};
}
Status WriteFileAtomic(const fs::path& target,std::string_view data,bool private_mode) {
    fs::path tmp=target;
    tmp+=".tmp."+RandomHex(12).Take();
    struct Cleanup { fs::path path; ~Cleanup(){std::error_code e;fs::remove(path,e);} } cleanup{tmp};
#ifdef _WIN32
    Local descriptor=private_mode ? private_descriptor() : Local{};
    SECURITY_ATTRIBUTES sa{sizeof(sa),descriptor.get(),FALSE};
    Native file(CreateFileW(tmp.c_str(),GENERIC_WRITE,0,&sa,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr));
#else
    Native file(open(tmp.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC,private_mode ? 0600 : 0666));
#endif
    if(!file) return Status::Error("create",tmp.u8string());
    while(!data.empty()) {
        auto chunk=std::min<size_t>(data.size(),1<<20);
#ifdef _WIN32
        DWORD n=0;
        if(!WriteFile(file.get(),data.data(),static_cast<DWORD>(chunk),&n,nullptr)||!n) return Status::Error("write");
#else
        auto n=write(file.get(),data.data(),chunk);
        if(n<0 && errno==EINTR) continue;
        if(n<=0) return Status::Error("write");
#endif
        data.remove_prefix(static_cast<size_t>(n));
    }
#ifdef _WIN32
    if(!FlushFileBuffers(file.get())) return Status::Error("flush");
#else
    if(fsync(file.get())) return Status::Error("fsync");
#endif
    file.reset();
    return MoveDurable(tmp,target);
}
Status RestrictFileToCurrentUserWin32(const fs::path& p) {
#ifdef _WIN32
    auto sd=private_descriptor();
    BOOL present,defaulted;
    PACL acl;
    if(!GetSecurityDescriptorDacl(sd.get(),&present,&acl,&defaulted) || !present ||
       SetNamedSecurityInfoW(const_cast<wchar_t*>(p.c_str()),SE_FILE_OBJECT,DACL_SECURITY_INFORMATION|PROTECTED_DACL_SECURITY_INFORMATION,
          nullptr,nullptr,acl,nullptr)!=ERROR_SUCCESS) return Status::Error("token_acl");
#else
    if(chmod(p.c_str(),0600)!=0) return Status::Error("token_mode");
#endif
    return {};
}
Status EnforcePosixPrivateStore(const fs::path& root) {
#ifndef _WIN32
    auto safe=[](const fs::path& p,bool dir){
        struct stat st{};
        return lstat(p.c_str(),&st)==0 && st.st_uid==geteuid() &&
            (dir ? S_ISDIR(st.st_mode) && (st.st_mode&0777)==0700 : S_ISREG(st.st_mode) && (st.st_mode&0077)==0);
    };
    if(!safe(root,true)) return Status::Error("insecure_store");
    for(const auto& e:fs::recursive_directory_iterator(root))
        if(!safe(e.path(),e.is_directory())) return Status::Error("insecure_store");
#else
    (void)root;
#endif
    return {};
}
std::string ReadFile(const fs::path& path,size_t limit) {
    std::ifstream in(path,std::ios::binary);
    if(!in) throw std::runtime_error("read: "+path.u8string());
    std::array<char,8192> block;
    std::string result;
    while(in) {
        in.read(block.data(),block.size()); auto n=static_cast<size_t>(in.gcount());
        if(n>limit-result.size()) throw std::runtime_error("oversize");
        result.append(block.data(),n);
    }
    if(in.bad()) throw std::runtime_error("read failed");
    return result;
}
double EpochNow(){ return duration<double>(system_clock::now().time_since_epoch()).count(); }
int ProcessId(){
#ifdef _WIN32
    return static_cast<int>(GetCurrentProcessId());
#else
    return getpid();
#endif
}
std::string FormatNowIsoLocal() {
    auto now=time(nullptr); std::tm local{};
#ifdef _WIN32
    localtime_s(&local,&now);
    auto offset=static_cast<int>(difftime(_mkgmtime(&local),now));
#else
    localtime_r(&now,&local);
    auto offset=static_cast<int>(local.tm_gmtoff);
#endif
    char date[32]{},zone[24]{};
    strftime(date,sizeof(date),"%Y-%m-%dT%H:%M:%S",&local);
    snprintf(zone,sizeof(zone),"%c%02d:%02d",offset<0?'-':'+',std::abs(offset)/3600,std::abs(offset)/60%60);
    return std::string(date)+zone;
}
bool PathUnder(std::string path,std::string base) {
    auto normalize=[](std::string& s) {
        std::replace(s.begin(),s.end(),'/','\\');
        for(char& c:s) if(c>='A'&&c<='Z') c=static_cast<char>(c+32);
        if(s.size()<3 || s[0]<'a'||s[0]>'z'||s[1]!=':'||s[2]!='\\'||s.find(':',2)!=s.npos) return false;
        for(size_t start=3;start<s.size();) {
            size_t end=s.find('\\',start);
            auto part=s.substr(start,end-start);
            if(part.empty() || part.back()=='.' || part.back()==' ' || part.find('\0')!=part.npos) return false;
            if(end==s.npos) break;
            start=end+1;
        }
        if(s.size()>3 && s.back()=='\\') s.pop_back();
        return true;
    };
    if(!normalize(path)||!normalize(base)) return false;
    if(path==base) return true;
    if(base.back()!='\\') base+='\\';
    return path.compare(0,base.size(),base)==0;
}
} // namespace muselink
