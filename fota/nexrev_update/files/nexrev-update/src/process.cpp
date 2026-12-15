#include "process.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <set>
#include <stdexcept>

#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace nexrev {

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t kCaptureLimit = 64 * 1024;
constexpr std::size_t kMaxLine = 16 * 1024;  // longer "lines" are passed on in pieces
constexpr int kProgressFd = 3;

int decode_status(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}

void close_fd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

std::vector<std::string> build_env(const std::vector<std::string>& extra) {
    std::set<std::string> overridden;
    for (const auto& e : extra) overridden.insert(e.substr(0, e.find('=')));
    std::vector<std::string> env;
    for (char** e = environ; e && *e; ++e) {
        const std::string entry(*e);
        if (!overridden.count(entry.substr(0, entry.find('=')))) env.push_back(entry);
    }
    env.insert(env.end(), extra.begin(), extra.end());
    return env;
}

// pipe() with both ends moved above fd 3, so the child's dup2() calls never
// clobber one another, and close-on-exec on our ends.
bool make_pipe(int p[2]) {
    int raw[2];
    if (::pipe(raw) != 0) return false;
    for (int i = 0; i < 2; ++i) {
        p[i] = ::fcntl(raw[i], F_DUPFD_CLOEXEC, 10);
        ::close(raw[i]);
    }
    if (p[0] < 0 || p[1] < 0) {
        close_fd(p[0]);
        close_fd(p[1]);
        return false;
    }
    return true;
}

double secs(Clock::duration d) { return std::chrono::duration<double>(d).count(); }

}  // namespace

double mono_seconds() { return secs(Clock::now().time_since_epoch()); }

ProcessResult run_process(const std::vector<std::string>& args, const ProcessOptions& opts) {
    if (args.empty()) throw std::runtime_error("run_process: empty argv");

    std::vector<std::string> argv_store(args);
    std::vector<char*> argv;
    for (auto& s : argv_store) argv.push_back(&s[0]);
    argv.push_back(nullptr);
    std::vector<std::string> env_store = build_env(opts.extra_env);
    std::vector<char*> envp;
    for (auto& s : env_store) envp.push_back(&s[0]);
    envp.push_back(nullptr);

    // [0] stdout, [1] stderr, [2] progress
    int pipes[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
    auto close_all = [&]() {
        for (auto& p : pipes) {
            close_fd(p[0]);
            close_fd(p[1]);
        }
    };
    const int npipes = opts.progress_fd ? 3 : 2;
    for (int i = 0; i < npipes; ++i) {
        if (!make_pipe(pipes[i])) {
            const int e = errno;
            close_all();
            throw std::runtime_error(std::string("pipe: ") + std::strerror(e));
        }
    }

    std::fflush(nullptr);  // our own output must reach the terminal first
    const auto started = Clock::now();
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int e = errno;
        close_all();
        throw std::runtime_error(std::string("fork: ") + std::strerror(e));
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        // Default signal handling for the child (the updater ignores nothing,
        // but be explicit: handlers must be able to trap SIGTERM themselves).
        ::signal(SIGTERM, SIG_DFL);
        ::signal(SIGINT, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);
        const int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            if (devnull != STDIN_FILENO) ::close(devnull);
        }
        ::dup2(pipes[0][1], STDOUT_FILENO);
        ::dup2(pipes[1][1], STDERR_FILENO);
        if (npipes == 3) ::dup2(pipes[2][1], kProgressFd);  // dup2 clears close-on-exec
        ::execve(argv[0], argv.data(), envp.data());
        ::dprintf(STDERR_FILENO, "cannot execute %s: %s\n", argv[0], std::strerror(errno));
        ::_exit(127);
    }
    ::setpgid(pid, pid);  // also from the parent, to avoid a race; errors are harmless
    int fds[3] = {-1, -1, -1};
    for (int i = 0; i < npipes; ++i) {
        close_fd(pipes[i][1]);
        fds[i] = pipes[i][0];
        // Non-blocking: a slow or silent child can never block the loop.
        ::fcntl(fds[i], F_SETFL, ::fcntl(fds[i], F_GETFL) | O_NONBLOCK);
    }

    ProcessResult result;
    std::string partial[3];
    auto emit_line = [&](int idx, std::string line) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (opts.on_line) opts.on_line(static_cast<Stream>(idx), line);
    };
    auto handle = [&](int idx, const char* buf, std::size_t n) {
        if (idx < 2) {
            std::string& dst = idx ? result.err : result.out;
            if (dst.size() < kCaptureLimit) dst.append(buf, std::min(n, kCaptureLimit - dst.size()));
        }
        std::string& p = partial[idx];
        p.append(buf, n);
        std::size_t pos;
        while ((pos = p.find('\n')) != std::string::npos) {
            emit_line(idx, p.substr(0, pos));
            p.erase(0, pos + 1);
        }
        if (p.size() > kMaxLine) {
            emit_line(idx, p);
            p.clear();
        }
    };
    // Reads what is available now; returns the number of bytes read. Closes
    // the fd on EOF / error.
    auto drain = [&](int idx) {
        char buf[4096];
        std::size_t total = 0;
        for (;;) {
            const ssize_t got = ::read(fds[idx], buf, sizeof buf);
            if (got > 0) {
                handle(idx, buf, static_cast<std::size_t>(got));
                total += static_cast<std::size_t>(got);
                continue;
            }
            if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return total;
            close_fd(fds[idx]);
            return total;
        }
    };

    const auto deadline = started + std::chrono::seconds(std::max(1, opts.timeout_seconds));
    auto last_activity = started;
    auto last_tick = started;
    Clock::time_point term_sent{};  // SIGTERM sent at (zero: not sent)
    bool kill_sent = false;
    Clock::time_point kill_sent_at{};
    int status = 0;
    bool exited = false;
    bool wait_failed = false;

    for (;;) {
        if (!exited) {
            const pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                exited = true;
            } else if (w < 0 && errno != EINTR) {
                exited = true;
                wait_failed = true;
            }
        }
        if (exited) {
            // Drain what's left without blocking: a background process the
            // script started could otherwise keep the pipes open forever.
            for (int i = 0; i < 3; ++i) {
                if (fds[i] >= 0) drain(i);
                close_fd(fds[i]);
            }
            break;
        }

        const auto now = Clock::now();
        // Limits: first SIGTERM to the group, then SIGKILL after the grace period.
        if (term_sent == Clock::time_point{}) {
            const bool over_total = now >= deadline;
            const bool over_stall =
                opts.stall_timeout_seconds > 0 && now - last_activity >= std::chrono::seconds(opts.stall_timeout_seconds);
            if (over_total || over_stall) {
                result.timed_out = over_total;
                result.stalled = !over_total;
                term_sent = now;
                result.kill_signal = SIGTERM;
                ::kill(-pid, SIGTERM);
                ::kill(pid, SIGTERM);
            }
        } else if (!kill_sent && now - term_sent >= std::chrono::seconds(std::max(0, opts.kill_grace_seconds))) {
            kill_sent = true;
            kill_sent_at = now;
            result.kill_signal = SIGKILL;
            ::kill(-pid, SIGKILL);
            ::kill(pid, SIGKILL);
        } else if (kill_sent && now - kill_sent_at >= std::chrono::seconds(30)) {
            // Not even SIGKILL ended it (stuck in the kernel, e.g. a hung
            // driver). Give up waiting; the zombie is reaped if it ever exits.
            wait_failed = true;
            for (int i = 0; i < 3; ++i) close_fd(fds[i]);
            break;
        }
        if (opts.on_tick && now - last_tick >= std::chrono::milliseconds(200)) {
            last_tick = now;
            opts.on_tick();
        }

        pollfd pfd[3];
        int which[3];
        nfds_t n = 0;
        for (int i = 0; i < 3; ++i) {
            if (fds[i] < 0) continue;
            pfd[n].fd = fds[i];
            pfd[n].events = POLLIN;
            pfd[n].revents = 0;
            which[n] = i;
            ++n;
        }
        if (n == 0) {
            ::usleep(50 * 1000);
            continue;
        }
        const int rc = ::poll(pfd, n, 100);
        if (rc <= 0) continue;  // timeout slice or EINTR: loop re-checks child and limits
        for (nfds_t k = 0; k < n; ++k) {
            if (!(pfd[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            if (drain(which[k]) > 0) last_activity = Clock::now();  // any byte = a sign of life
        }
    }

    for (int i = 0; i < 3; ++i) {
        if (!partial[i].empty()) emit_line(i, partial[i]);
    }
    // Clean up after the handler (HC-6): anything still running in its
    // process group (a forgotten background server, a stuck child) is stopped.
    if (::kill(-pid, 0) == 0) {
        result.leftovers_killed = true;
        ::kill(-pid, SIGTERM);
        for (int i = 0; i < 20 && ::kill(-pid, 0) == 0; ++i) ::usleep(50 * 1000);
        ::kill(-pid, SIGKILL);
    }
    result.duration_s = secs(Clock::now() - started);
    result.returncode = wait_failed ? -1 : decode_status(status);
    if (result.kill_signal == SIGTERM && result.returncode == -SIGKILL) result.kill_signal = SIGKILL;
    return result;
}

}  // namespace nexrev
