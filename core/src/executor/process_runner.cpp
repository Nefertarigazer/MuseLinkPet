#include "muselink/executor/process_runner.h"
#include "muselink/common/json.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace muselink {
namespace {
using namespace std::chrono;
struct Channel {
    std::string bytes;
    bool clipped = false;
    void Append(const char *data, size_t count, size_t cap) {
        const auto keep = std::min(count, cap - bytes.size());
        bytes.append(data, keep);
        clipped |= keep < count;
    }
};
ProcessResult Fail(std::string error) {
    ProcessResult r;
    r.state = TriState::kFailed;
    r.launch_failed = true;
    r.host_error = std::move(error);
    return r;
}
struct Drains {
    std::thread out, err;
    ~Drains() { Join(); }
    void Join() {
        if (out.joinable())
            out.join();
        if (err.joinable())
            err.join();
    }
};
#ifdef _WIN32
struct HandleTraits {
    using Type = HANDLE;
    static HANDLE invalid() { return nullptr; }
    static void close(HANDLE h) { CloseHandle(h); }
};
using Handle = UniqueResource<HandleTraits>;

std::wstring CommandLine(const std::vector<std::string> &args) {
    std::wstring line;
    for (const auto &arg : args) {
        if (!line.empty())
            line += L' ';
        const auto text = Wide(arg);
        if (!text.empty() && text.find_first_of(L" \t\n\r\"") == text.npos) {
            line += text;
            continue;
        }
        line += L'"';
        size_t slashes = 0;
        for (wchar_t c : text) {
            if (c == L'\\') {
                ++slashes;
                continue;
            }
            line.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
            slashes = 0;
            line += c;
        }
        line.append(2 * slashes, L'\\');
        line += L'"';
    }
    return line;
}
struct Pipe {
    Handle read, write;
    bool Open(SECURITY_ATTRIBUTES &sa) {
        HANDLE r, w;
        if (!CreatePipe(&r, &w, &sa, 0))
            return false;
        read.reset(r);
        write.reset(w);
        return SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0) != FALSE;
    }
};
struct AttributeList {
    std::vector<unsigned char> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    bool Open() {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        storage.resize(bytes);
        auto candidate = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(candidate, 1, 0, &bytes))
            return false;
        list = candidate;
        return true;
    }
    ~AttributeList() {
        if (list)
            DeleteProcThreadAttributeList(list);
    }
};
struct Job {
    Handle handle{CreateJobObjectW(nullptr, nullptr)};
    void Kill() {
        if (handle) {
            TerminateJobObject(handle.get(), 137);
            handle.reset();
        }
    }
    ~Job() { Kill(); }
};
ProcessResult Execute(const ProcessSpec &spec, Channel &out, Channel &err) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Pipe stdout_pipe, stderr_pipe;
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (input.get() == INVALID_HANDLE_VALUE) {
        input.release();
        return Fail("open NUL");
    }
    if (!stdout_pipe.Open(sa) || !stderr_pipe.Open(sa))
        return Fail("create pipes");

    Drains readers;
    Job job;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.handle || !SetInformationJobObject(job.handle.get(), JobObjectExtendedLimitInformation,
                                                &limits, sizeof(limits)))
        return Fail("configure job");
    AttributeList attributes;
    HANDLE inherited[]{input.get(), stdout_pipe.write.get(), stderr_pipe.write.get()};
    if (!attributes.Open() ||
        !UpdateProcThreadAttribute(attributes.list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                   sizeof(inherited), nullptr, nullptr))
        return Fail("set process handle list");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = inherited[0];
    startup.StartupInfo.hStdOutput = inherited[1];
    startup.StartupInfo.hStdError = inherited[2];
    startup.lpAttributeList = attributes.list;
    auto line = CommandLine(spec.argv);
    const auto executable = Wide(spec.argv.front());
    PROCESS_INFORMATION pi{};
    const auto flags =
        CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
    if (!CreateProcessW(
            executable.find_first_of(L"\\/:") != executable.npos ? executable.c_str() : nullptr,
            line.data(), nullptr, nullptr, TRUE, flags, nullptr,
            spec.working_dir.empty() ? nullptr : spec.working_dir.c_str(), &startup.StartupInfo, &pi))
        return Fail("CreateProcessW " + std::to_string(GetLastError()));
    Handle process(pi.hProcess), thread(pi.hThread);
    if (!AssignProcessToJobObject(job.handle.get(), process.get())) {
        TerminateProcess(process.get(), 137);
        WaitForSingleObject(process.get(), INFINITE);
        return Fail("assign process to job");
    }
    stdout_pipe.write.reset();
    stderr_pipe.write.reset();
    if (ResumeThread(thread.get()) == static_cast<DWORD>(-1))
        return Fail("resume process");
    auto drain = [cap = spec.max_output_bytes](HANDLE pipe, Channel &channel) {
        char buf[16384];
        DWORD read = 0;
        while (::ReadFile(pipe, buf, sizeof(buf), &read, nullptr) && read)
            channel.Append(buf, read, cap);
    };
    readers.out = std::thread(drain, stdout_pipe.read.get(), std::ref(out));
    readers.err = std::thread(drain, stderr_pipe.read.get(), std::ref(err));
    const auto wait = WaitForSingleObject(
        process.get(), static_cast<DWORD>(std::min<int64_t>(spec.timeout_ms, INT_MAX)));
    ProcessResult result;
    result.timed_out = wait == WAIT_TIMEOUT;
    job.Kill();
    WaitForSingleObject(process.get(), INFINITE);
    readers.Join();
    DWORD code = 0;
    if (GetExitCodeProcess(process.get(), &code))
        result.exit_code = static_cast<int>(code);
    if (wait == WAIT_OBJECT_0)
        result.state = code == 0 ? TriState::kVerified : TriState::kFailed;
    else if (!result.timed_out)
        result.host_error = "wait failed";
    return result;
}
#else
struct FdTraits {
    using Type = int;
    static int invalid() { return -1; }
    static void close(int fd) { close_fd(fd); }
    static void close_fd(int fd) { ::close(fd); }
};
using Fd = UniqueResource<FdTraits>;
struct Pipe {
    Fd read, write;
    bool Open() {
        int pipe[2];
        if (pipe2(pipe, O_CLOEXEC) < 0)
            return false;
        read.reset(pipe[0]);
        write.reset(pipe[1]);
        return true;
    }
};
std::string Resolve(const ProcessSpec &spec) {
    const auto &name = spec.argv.front();
    auto base = spec.working_dir.empty() ? fs::current_path() : fs::absolute(spec.working_dir);
    if (name.find('/') != name.npos)
        return (base / name).string();
    const char *setting = std::getenv("PATH");
    std::string path = setting ? setting : "/usr/bin:/bin";
    for (size_t start = 0; start <= path.size();) {
        const auto end = path.find(':', start);
        const auto candidate = base / path.substr(start, end - start) / name;
        if (access(candidate.c_str(), X_OK) == 0 && fs::is_regular_file(candidate))
            return candidate.string();
        if (end == path.npos)
            break;
        start = end + 1;
    }
    return {};
}
struct ProcessGroup {
    pid_t pid;
    ~ProcessGroup() { Finish(); }
    int Finish() {
        if (pid <= 0)
            return -1;
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL); // Covers failure to establish the group.
        int status = -1;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        // Linux as a subreaper adopts grandchildren as their parents exit.
        int ignored;
        while (true) {
            const auto child = waitpid(-pid, &ignored, 0);
            if (child < 0 && errno != EINTR)
                break;
        }
        pid = -1;
        return status;
    }
};
ProcessResult Execute(const ProcessSpec &spec, Channel &out, Channel &err) {
    static const bool subreaper = prctl(PR_SET_CHILD_SUBREAPER, 1) == 0;
    if (!subreaper)
        return Fail("set child subreaper");
    const auto executable = Resolve(spec);
    if (executable.empty())
        return Fail("executable unavailable");
    std::vector<char *> argv;
    for (const auto &arg : spec.argv)
        argv.push_back(const_cast<char *>(arg.c_str()));
    argv.push_back(nullptr);

    Fd input(open("/dev/null", O_RDONLY | O_CLOEXEC));
    Pipe stdout_pipe, stderr_pipe, launch;
    if (!input || !stdout_pipe.Open() || !stderr_pipe.Open() || !launch.Open())
        return Fail("create pipes");
    const auto until = steady_clock::now() + milliseconds(spec.timeout_ms);
    const auto pid = fork();
    if (pid == 0) {
        if (setpgid(0, 0) == 0 && dup2(input.get(), STDIN_FILENO) >= 0 &&
            dup2(stdout_pipe.write.get(), STDOUT_FILENO) >= 0 &&
            dup2(stderr_pipe.write.get(), STDERR_FILENO) >= 0 &&
            (spec.working_dir.empty() || chdir(spec.working_dir.c_str()) == 0)) {
            execv(executable.c_str(), argv.data());
        }
        const int error = errno;
        const auto ignored = write(launch.write.get(), &error, sizeof(error));
        (void)ignored;
        _exit(127);
    }
    if (pid < 0)
        return Fail("fork failed");
    std::atomic<bool> finished{false};
    Drains readers;
    ProcessGroup group{pid};
    setpgid(pid, pid);
    stdout_pipe.write.reset();
    stderr_pipe.write.reset();
    launch.write.reset();
    auto drain = [cap = spec.max_output_bytes, &finished](int fd, Channel &channel) {
        char buf[16384];
        pollfd desc{fd, POLLIN, 0};
        while (true) {
            int ready = poll(&desc, 1, finished.load() ? 0 : 30);
            if (ready == 0 && !finished.load())
                continue;
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready <= 0 || !(desc.revents & (POLLIN | POLLHUP)))
                break;
            const auto n = read(fd, buf, sizeof(buf));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            channel.Append(buf, static_cast<size_t>(n), cap);
        }
    };
    try {
        readers.out = std::thread(drain, stdout_pipe.read.get(), std::ref(out));
        readers.err = std::thread(drain, stderr_pipe.read.get(), std::ref(err));
    } catch (...) {
        finished.store(true);
        throw;
    }
    ProcessResult result;
    for (;;) {
        siginfo_t info{};
        if (waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) < 0 &&
            errno != EINTR) {
            result.host_error = "wait failed";
            break;
        }
        if (info.si_pid)
            break;
        if (steady_clock::now() >= until) {
            result.timed_out = true;
            break;
        }
        std::this_thread::sleep_for(milliseconds(3));
    }
    const auto status = group.Finish();
    finished.store(true);
    readers.Join();
    int launch_error = 0;
    if (read(launch.read.get(), &launch_error, sizeof(launch_error)) > 0)
        return Fail("exec " + std::to_string(launch_error));
    if (status >= 0)
        result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    if (!result.timed_out && result.host_error.empty())
        result.state = result.exit_code == 0 ? TriState::kVerified : TriState::kFailed;
    return result;
}
#endif
} // namespace

ProcessResult RunProcess(const ProcessSpec &spec) {
    using namespace std::chrono;
    if (spec.argv.empty() || spec.argv.front().empty())
        return Fail("empty executable");
    for (const auto &arg : spec.argv)
        if (arg.find('\0') != arg.npos)
            return Fail("NUL in argv");
    if (spec.timeout_ms <= 0) {
        ProcessResult r;
        r.timed_out = true;
        return r;
    }
    const auto start = steady_clock::now();
    Channel out, err;
    ProcessResult result;
    try {
        result = Execute(spec, out, err);
    } catch (const std::exception &e) {
        result = Fail(e.what());
    }
    result.stdout_text = std::move(out.bytes);
    result.stderr_text = std::move(err.bytes);
    result.output_truncated = out.clipped || err.clipped;
    result.elapsed_ms = duration_cast<milliseconds>(steady_clock::now() - start).count();
    return result;
}

std::string RepairUtf8(std::string_view input) {
    std::string result;
    result.reserve(input.size());
    size_t i = 0;
    while (i < input.size()) {
        const auto c = static_cast<unsigned char>(input[i]);
        size_t n = c < 0x80 ? 1 : c < 0xc2 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : c <= 0xf4 ? 4 : 0;
        if (n > 1) {
            try {
                Utf8Length(input.substr(i, n));
            } catch (const std::runtime_error &) {
                n = 0;
            }
        }
        if (n && n <= input.size() - i) {
            result.append(input.substr(i, n));
            i += n;
        } else {
            result += "\xef\xbf\xbd";
            ++i;
        }
    }
    return result;
}
} // namespace muselink
