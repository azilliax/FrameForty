// SPDX-License-Identifier: GPL-2.0-only
// Linux: a systemd-logind inhibitor, held by `systemd-inhibit` running `cat` on a pipe from
// this process. When the pipe closes, also because this process crashed or was killed, cat
// ends and the inhibitor with it. Without systemd nothing happens.
//
// "sleep" as well as "idle": desktops do their own idle timing and then ask logind to
// suspend, which only a "sleep" inhibitor holds back. So choosing Suspend during a scan is
// held back too; closing a laptop's lid still suspends (logind's default).
#include "awake.hpp"

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "common.hpp"

extern char** environ;

namespace cs {

KeepAwake::KeepAwake(const std::string& reason) {
    int p[2];
    // O_CLOEXEC: the child gets only the read end (as stdin); were the write end inherited
    // too, cat would never see the pipe close.
    if (::pipe2(p, O_CLOEXEC) != 0) return;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    posix_spawn_file_actions_adddup2(&fa, p[0], 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);  // Ctrl+C in a terminal is for us, not for it
    std::string why = "--why=" + reason;
    const char* argv[] = {"systemd-inhibit", "--what=idle:sleep", "--who=FrameForty", why.c_str(),
                          "--mode=block", "cat", nullptr};
    pid_t pid = 0;
    int e = ::posix_spawnp(&pid, argv[0], &fa, &at, const_cast<char**>(argv), environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    ::close(p[0]);
    if (e != 0) {
        ::close(p[1]);
        logf(Level::Debug, "keep-awake: couldn't run systemd-inhibit: %s", std::strerror(e));  // failures are ignored
        return;
    }
    id_ = unsigned(pid);
    fd_ = p[1];
    held_ = true;
}

KeepAwake::~KeepAwake() {
    if (!held_) return;
    ::close(fd_);
    while (::waitpid(pid_t(id_), nullptr, 0) < 0 && errno == EINTR) {
    }
}

}  // namespace cs
