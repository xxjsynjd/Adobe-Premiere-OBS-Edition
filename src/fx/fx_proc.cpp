// 外部效果插件的进程通道实现。协议见 fx_proc.hpp 顶部。
#include "fx_proc.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace apoe {
namespace fx {

#ifdef _WIN32
// ───────────────────────── Windows ─────────────────────────
struct Proc::Impl {
    HANDLE pid = nullptr;
    HANDLE in_w = nullptr;   // 我们写 → 子进程 stdin
    HANDLE out_r = nullptr;  // 我们读 ← 子进程 stdout
    DWORD exit_code = 0;
    bool exited = false;
};

namespace {

std::wstring widen(const std::string &s) {
    if (s.empty())
        return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

// 拼环境块（继承当前进程 + 追加）
std::vector<wchar_t> build_env(const std::vector<std::pair<std::string, std::string>> &extra) {
    std::vector<wchar_t> block;
    LPWCH cur = GetEnvironmentStringsW();
    if (cur) {
        for (LPWCH p = cur; *p; p += wcslen(p) + 1) {
            block.insert(block.end(), p, p + wcslen(p));
            block.push_back(L'\0');
        }
        FreeEnvironmentStringsW(cur);
    }
    for (const auto &kv : extra) {
        std::wstring line = widen(kv.first + "=" + kv.second);
        block.insert(block.end(), line.begin(), line.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

}  // namespace

Proc::Proc() = default;
Proc::~Proc() { stop(); }

int Proc::pid() const { return 0; }

int Proc::exit_code() const {
    return (impl_ && impl_->exited) ? (int)impl_->exit_code : 0;
}

bool Proc::start(const Launch &l, std::string &err) {
    stop();
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr;
    if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0)) {
        err = "CreatePipe 失败";
        return false;
    }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd = L"\"" + widen(l.path) + L"\"";
    for (const auto &a : l.args)
        cmd += L" \"" + widen(a) + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_r;
    si.hStdOutput = out_w;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);

    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> env = build_env(l.env);
    BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env.data(), nullptr,
                             &si, &pi);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (!ok) {
        err = "启动失败（CreateProcess error=" + std::to_string(GetLastError()) + "）";
        CloseHandle(in_w);
        CloseHandle(out_r);
        return false;
    }
    CloseHandle(pi.hThread);
    auto *im = new Impl;
    im->pid = pi.hProcess;
    im->in_w = in_w;
    im->out_r = out_r;
    impl_ = im;
    return true;
}

bool Proc::write_all(const void *p, size_t n, std::string &err) {
    if (!impl_ || !impl_->in_w) {
        err = "进程没起来";
        return false;
    }
    const char *c = (const char *)p;
    size_t left = n;
    while (left > 0) {
        DWORD chunk = (DWORD)(left > 65536 ? 65536 : left);
        DWORD wrote = 0;
        if (!WriteFile(impl_->in_w, c, chunk, &wrote, nullptr) || wrote == 0) {
            err = "写管道失败";
            return false;
        }
        c += wrote;
        left -= wrote;
    }
    return true;
}

bool Proc::read_all(void *p, size_t n, std::string &err) {
    if (!impl_ || !impl_->out_r) {
        err = "进程没起来";
        return false;
    }
    char *c = (char *)p;
    size_t left = n;
    while (left > 0) {
        DWORD chunk = (DWORD)(left > 65536 ? 65536 : left);
        DWORD got = 0;
        if (!ReadFile(impl_->out_r, c, chunk, &got, nullptr) || got == 0) {
            err = "插件提前退出（读管道 EOF）";
            return false;
        }
        c += got;
        left -= got;
    }
    return true;
}

int Proc::read_chunk(void *p, size_t cap, int timeout_ms, std::string &err) {
    if (!impl_ || !impl_->out_r) {
        err = "进程没起来";
        return -1;
    }
    auto t0 = std::chrono::steady_clock::now();
    while (true) {
        DWORD avail = 0;
        if (!PeekNamedPipe(impl_->out_r, nullptr, 0, nullptr, &avail, nullptr)) {
            err = "PeekNamedPipe 失败";
            return -1;
        }
        if (avail > 0) {
            DWORD want = avail > (DWORD)cap ? (DWORD)cap : avail;
            DWORD got = 0;
            if (!ReadFile(impl_->out_r, p, want, &got, nullptr) || got == 0) {
                err = "读管道 EOF";
                return -1;
            }
            return (int)got;
        }
        if (!alive()) {
            err = "插件已退出";
            return -1;
        }
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0)
                .count() > timeout_ms)
            return 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

bool Proc::alive() const {
    if (!impl_ || !impl_->pid)
        return false;
    if (impl_->exited)
        return false;
    DWORD code = 0;
    if (WaitForSingleObject(impl_->pid, 0) == WAIT_OBJECT_0) {
        GetExitCodeProcess(impl_->pid, &code);
        impl_->exit_code = code;
        impl_->exited = true;
        return false;
    }
    return true;
}

void Proc::stop() {
    if (!impl_)
        return;
    if (impl_->in_w) {
        CloseHandle(impl_->in_w);
        impl_->in_w = nullptr;
    }
    if (impl_->pid) {
        if (!impl_->exited && WaitForSingleObject(impl_->pid, 300) != WAIT_OBJECT_0)
            TerminateProcess(impl_->pid, 0);
        DWORD code = 0;
        if (GetExitCodeProcess(impl_->pid, &code)) {
            impl_->exit_code = code;
            impl_->exited = true;
        }
        CloseHandle(impl_->pid);
        impl_->pid = nullptr;
    }
    if (impl_->out_r) {
        CloseHandle(impl_->out_r);
        impl_->out_r = nullptr;
    }
    delete impl_;
    impl_ = nullptr;
}

bool capture(const Launch &l, const std::string &input, std::string &out, std::string &err,
             int timeout_ms, int *exit_code) {
    Proc p;
    if (!p.start(l, err))
        return false;
    if (!input.empty())
        p.write_all(input.data(), input.size(), err);
    out.clear();
    char buf[4096];
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        auto left = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - std::chrono::steady_clock::now())
                        .count();
        if (left <= 0)
            break;
        std::string e2;
        int n = p.read_chunk(buf, sizeof(buf), left > 200 ? 200 : left, e2);
        if (n > 0) {
            out.append(buf, (size_t)n);
            if (out.size() > 65536)
                break;
            continue;
        }
        if (n < 0)
            break;  // EOF / 出错
    }
    p.stop();
    if (exit_code)
        *exit_code = p.exit_code();
    return !out.empty();
}

#else
// ───────────────────────── POSIX ─────────────────────────
struct Proc::Impl {
    pid_t pid = -1;
    int in_fd = -1;   // 我们写 → 子进程 stdin
    int out_fd = -1;  // 我们读 ← 子进程 stdout
    int exit_code = 0;
    bool reaped = false;
};

Proc::Proc() = default;
Proc::~Proc() { stop(); }

int Proc::pid() const { return impl_ ? (int)impl_->pid : 0; }

int Proc::exit_code() const { return impl_ ? impl_->exit_code : 0; }

bool Proc::start(const Launch &l, std::string &err) {
    stop();
    int in_pipe[2] = {-1, -1}, out_pipe[2] = {-1, -1};
    if (pipe(in_pipe) != 0) {
        err = std::string("pipe 失败: ") + strerror(errno);
        return false;
    }
    if (pipe(out_pipe) != 0) {
        err = std::string("pipe 失败: ") + strerror(errno);
        close(in_pipe[0]);
        close(in_pipe[1]);
        return false;
    }

    // fork 之前把 argv/envp 都准备好：多线程下 fork 之后不能再 malloc
    std::vector<std::string> arg_store;
    arg_store.push_back(l.path);
    for (const auto &a : l.args)
        arg_store.push_back(a);
    std::vector<char *> argv;
    for (auto &s : arg_store)
        argv.push_back(&s[0]);
    argv.push_back(nullptr);

    std::vector<std::string> env_store;
    for (char **e = environ; e && *e; ++e)
        env_store.push_back(*e);
    for (const auto &kv : l.env)
        env_store.push_back(kv.first + "=" + kv.second);
    std::vector<char *> envp;
    for (auto &s : env_store)
        envp.push_back(&s[0]);
    envp.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) {
        err = std::string("fork 失败: ") + strerror(errno);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return false;
    }
    if (pid == 0) {
        // 子进程
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        execve(l.path.c_str(), argv.data(), envp.data());
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);
    auto *im = new Impl;
    im->pid = pid;
    im->in_fd = in_pipe[1];
    im->out_fd = out_pipe[0];
#ifdef F_SETPIPE_SZ
    // 管道默认 64KB，一帧 1080p RGBA 要 8MB —— 加大能少几轮系统调用
    fcntl(im->in_fd, F_SETPIPE_SZ, 1 << 20);
#endif
    impl_ = im;
    return true;
}

bool Proc::write_all(const void *p, size_t n, std::string &err) {
    if (!impl_ || impl_->in_fd < 0) {
        err = "进程没起来";
        return false;
    }
    const char *c = (const char *)p;
    size_t left = n;
    while (left > 0) {
        ssize_t w = ::write(impl_->in_fd, c, left);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            err = std::string("写管道失败: ") + strerror(errno);
            return false;
        }
        c += w;
        left -= (size_t)w;
    }
    return true;
}

bool Proc::read_all(void *p, size_t n, std::string &err) {
    if (!impl_ || impl_->out_fd < 0) {
        err = "进程没起来";
        return false;
    }
    char *c = (char *)p;
    size_t left = n;
    while (left > 0) {
        ssize_t r = ::read(impl_->out_fd, c, left);
        if (r == 0) {
            err = "插件提前退出（读管道 EOF）";
            return false;
        }
        if (r < 0) {
            if (errno == EINTR)
                continue;
            err = std::string("读管道失败: ") + strerror(errno);
            return false;
        }
        c += r;
        left -= (size_t)r;
    }
    return true;
}

int Proc::read_chunk(void *p, size_t cap, int timeout_ms, std::string &err) {
    if (!impl_ || impl_->out_fd < 0) {
        err = "进程没起来";
        return -1;
    }
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(impl_->out_fd, &rs);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int r = select(impl_->out_fd + 1, &rs, nullptr, nullptr, &tv);
    if (r == 0)
        return 0;  // 超时
    if (r < 0) {
        if (errno == EINTR)
            return 0;
        err = std::string("select 失败: ") + strerror(errno);
        return -1;
    }
    ssize_t got = ::read(impl_->out_fd, p, cap);
    if (got == 0) {
        err = "读管道 EOF";
        return -1;
    }
    if (got < 0) {
        if (errno == EINTR)
            return 0;
        err = std::string("读管道失败: ") + strerror(errno);
        return -1;
    }
    return (int)got;
}

bool Proc::alive() const {
    if (!impl_ || impl_->pid <= 0 || impl_->reaped)
        return false;
    int st = 0;
    pid_t r = waitpid(impl_->pid, &st, WNOHANG);
    if (r == impl_->pid) {
        impl_->reaped = true;
        impl_->exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        return false;
    }
    return true;
}

void Proc::stop() {
    if (!impl_)
        return;
    if (impl_->in_fd >= 0) {
        close(impl_->in_fd);
        impl_->in_fd = -1;
    }
    if (impl_->pid > 0) {
        if (!impl_->reaped) {
            int st = 0;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
            pid_t r = 0;
            do {
                r = waitpid(impl_->pid, &st, WNOHANG);
                if (r == impl_->pid)
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            } while (std::chrono::steady_clock::now() < deadline);
            if (r != impl_->pid) {
                kill(impl_->pid, SIGTERM);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                if (waitpid(impl_->pid, &st, WNOHANG) != impl_->pid)
                    kill(impl_->pid, SIGKILL);
                waitpid(impl_->pid, &st, 0);
            }
            impl_->exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            impl_->reaped = true;
        }
    }
    if (impl_->out_fd >= 0) {
        close(impl_->out_fd);
        impl_->out_fd = -1;
    }
    delete impl_;
    impl_ = nullptr;
}

bool capture(const Launch &l, const std::string &input, std::string &out, std::string &err,
             int timeout_ms, int *exit_code) {
    Proc p;
    if (!p.start(l, err))
        return false;
    if (!input.empty())
        p.write_all(input.data(), input.size(), err);
    out.clear();
    char buf[4096];
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        int left = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                       deadline - std::chrono::steady_clock::now())
                       .count();
        if (left <= 0)
            break;
        std::string e2;
        int n = p.read_chunk(buf, sizeof(buf), left > 200 ? 200 : left, e2);
        if (n > 0) {
            out.append(buf, (size_t)n);
            if (out.size() > 65536)
                break;
            continue;
        }
        if (n < 0)
            break;
    }
    p.stop();
    if (exit_code)
        *exit_code = p.exit_code();
    return !out.empty();
}

#endif

}  // namespace fx
}  // namespace apoe
