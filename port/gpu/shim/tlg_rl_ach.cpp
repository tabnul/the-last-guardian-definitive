// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: trophies to RecompLauncher's achievements, see tlg_rl_ach.h.
#include "tlg_rl_ach.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "tlg_trophy.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace TlgRlAch {
namespace {

std::atomic<bool> quiet{false};
std::mutex queue_mutex;
std::deque<std::string> queue; // lines waiting to be sent (new unlocks)

std::string NativeLine(int id, bool earlier) {
    return "{\"t\":\"native\",\"id\":" + std::to_string(id) + (earlier ? ",\"earlier\":true}\n" : "}\n");
}

// The platinum (id 0) is left out: RecompLauncher's lists leave it out, finishing the list is Mastered.
void OnUnlock(int id) {
    if (id <= 0) return;
    std::scoped_lock lock{queue_mutex};
    queue.push_back(NativeLine(id, false));
}

// One connection to the launcher. Windows: the pipe is in byte mode; a synchronous handle runs one
// call at a time, so one thread writes and polls for input (PeekNamedPipe) instead of a blocking read.
class Link {
public:
    explicit Link(std::string name) : name_(std::move(name)) {}
    ~Link() { Close(); }

#ifdef _WIN32
    bool Open() {
        for (int tries = 0; tries < 3; ++tries) {
            pipe_ = CreateFileA(name_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (pipe_ != INVALID_HANDLE_VALUE) return true;
            if (GetLastError() != ERROR_PIPE_BUSY || !WaitNamedPipeA(name_.c_str(), 2000)) return false;
        }
        return false;
    }
    void Close() {
        if (pipe_ != INVALID_HANDLE_VALUE) CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }
    bool Send(const std::string& line) {
        DWORD done = 0;
        return WriteFile(pipe_, line.data(), DWORD(line.size()), &done, nullptr) && done == line.size();
    }
    // Appends what has arrived; false when the pipe broke.
    bool Poll(std::string& in) {
        DWORD ready = 0;
        if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &ready, nullptr)) return false;
        while (ready > 0) {
            char buf[512];
            DWORD got = 0;
            if (!ReadFile(pipe_, buf, ready < sizeof(buf) ? ready : DWORD(sizeof(buf)), &got, nullptr)) return false;
            in.append(buf, got);
            ready -= got;
        }
        return true;
    }

private:
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
#else
    bool Open() {
        sockaddr_un addr{};
        if (name_.size() >= sizeof(addr.sun_path)) return false;
        fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd_ < 0) return false;
        addr.sun_family = AF_UNIX;
        name_.copy(addr.sun_path, name_.size());
        if (connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) return true;
        Close();
        return false;
    }
    void Close() {
        if (fd_ >= 0) close(fd_);
        fd_ = -1;
    }
    bool Send(const std::string& line) {
        size_t at = 0;
        while (at < line.size()) {
            const ssize_t n = send(fd_, line.data() + at, line.size() - at, MSG_NOSIGNAL);
            if (n <= 0) return false;
            at += size_t(n);
        }
        return true;
    }
    bool Poll(std::string& in) {
        char buf[512];
        for (;;) {
            const ssize_t n = recv(fd_, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) {
                in.append(buf, size_t(n));
                continue;
            }
            if (n == 0) return false; // the launcher closed it
            return errno == EAGAIN || errno == EWOULDBLOCK;
        }
    }

private:
    int fd_ = -1;
#endif
    std::string name_;
};

// The launcher's lines: only "quiet" matters to us (list, peek: memory rules, which we don't use).
void Handle(const std::string& line) {
    if (line.find("\"quiet\"") != std::string::npos && !quiet.exchange(true))
        std::printf("RecompLauncher: achievements on, its own pop-ups replace ours\n");
}

bool Session(Link& link) {
    {
        std::scoped_lock lock{queue_mutex};
        queue.clear(); // everything up to now goes out as "earlier" below
    }
    if (!link.Send("{\"t\":\"hello\",\"sdk\":\"tlg-rl/1\",\"console\":\"ps4\",\"memory\":false,"
                   "\"game\":\"the-last-guardian-definitive\"}\n"))
        return false;
    int earlier = 0;
    auto list = TlgTrophy::List();
    for (auto& e : TlgTrophy::ListExtra()) list.push_back(std::move(e));
    for (const auto& e : list) {
        if (!e.unlocked_at || e.id <= 0) continue;
        if (!link.Send(NativeLine(e.id, true))) return false;
        ++earlier;
    }
    std::printf("RecompLauncher: achievements link up, %d earlier unlocks sent\n", earlier);
    std::string in;
    for (;;) {
        for (;;) {
            std::string line;
            {
                std::scoped_lock lock{queue_mutex};
                if (queue.empty()) break;
                line = std::move(queue.front());
                queue.pop_front();
            }
            if (!link.Send(line)) return false;
            std::printf("RecompLauncher: sent %.*s\n", int(line.size() - 1), line.c_str());
        }
        if (!link.Poll(in)) return false;
        for (size_t nl; (nl = in.find('\n')) != std::string::npos; in.erase(0, nl + 1))
            Handle(in.substr(0, nl));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void Run(std::string name) {
    // A broken link is tried again (the launcher keeps a spare pipe), up to 10 times in a row.
    for (int fails = 0; fails < 10;) {
        Link link(name);
        if (link.Open()) {
            fails = 0;
            Session(link);
            std::printf("RecompLauncher: achievements link closed\n");
        } else {
            ++fails;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
    std::printf("RecompLauncher: achievements link given up\n");
}

} // namespace

void Start() {
    static std::once_flag once;
    const char* session = std::getenv("RL_SESSION");
    if (!session || !*session) return;
    if (std::string(session).starts_with("tcp:")) return; // Android only
    std::call_once(once, [name = std::string(session)] {
        TlgTrophy::SetUnlockHook(OnUnlock);
        std::thread(Run, name).detach();
        std::printf("RecompLauncher: achievements link to %s\n", name.c_str());
    });
}

bool Quiet() {
    return quiet.load();
}

} // namespace TlgRlAch
