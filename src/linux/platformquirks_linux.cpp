/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2025 Raspberry Pi Ltd
 *
 * Linux platform-specific implementation.
 *
 * Design notes:
 * - Uses modern Linux APIs: poll() instead of select(), eventfd() for signaling
 * - All fds created with CLOEXEC to prevent leaks to child processes
 * - Thread-safe: uses reentrant functions (getpwuid_r) and proper synchronization
 * - Netlink for network monitoring (no polling, kernel pushes events)
 */

#include "../platformquirks.h"
#include "../userfiles.h"
#include "x11hostaccess.h"
#include <cstdlib>
#include <unistd.h>
#include <grp.h>
#include <pwd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/mount.h>
#include <sys/eventfd.h>  // eventfd for modern thread signaling
#include <sys/utsname.h>   // uname() for kernel version logging
#include <poll.h>          // poll() instead of select()
#include <signal.h>        // Signal masking for worker thread
#include <net/if.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <mntent.h>
#include <cstdio>
#include <cstring>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <pthread.h>
#include <atomic>
#include <mutex>
#include <net/if_arp.h>
#include <QDebug>
#include <QProcess>
#include <QProcessEnvironment>
#include <QFile>
#include <QSaveFile>
#include <QStandardPaths>
#include <QDir>
#include <QFileInfo>
#include <QDateTime>
#include <QSize>
#include <QCryptographicHash>
#include <QUrl>
#include <filesystem>
#include <QUuid>
#include <vector>
#include <string>

#ifdef QT_DBUS_LIB
// xdg-desktop-portal OpenURI is only used by builds that link Qt DBus (the GUI
// app). QT_DBUS_LIB is defined automatically by Qt when the DBus module is
// linked, so the CLI build and the DBus-free PAL unit test exclude this cleanly.
#include <QVariant>
#include <QMap>
#include <QDBusConnection>
#include <QDBusMessage>
#endif

namespace {
    // Network monitoring state
    int g_netlinkSocket = -1;
    pthread_t g_monitorThread;
    std::atomic<bool> g_monitorRunning{false};
    int g_stopEventFd = -1;  // eventfd for signaling thread to stop (more efficient than pipe)
    PlatformQuirks::NetworkStatusCallback g_networkCallback = nullptr;
    pthread_mutex_t g_callbackMutex = PTHREAD_MUTEX_INITIALIZER;
    
    // Cached network connectivity state (updated by netlink monitor)
    std::atomic<bool> g_cachedNetworkConnectivity{false};
    std::atomic<bool> g_networkConnectivityCacheValid{false};

    // See setClockFloor(). 0 means no floor.
    std::atomic<long long> g_clockFloorSecs{0};
    
    void* netlinkMonitorThread(void* arg) {
        (void)arg;
        
        // Block all signals in this thread - let the main thread handle them
        // This prevents EINTR interruptions and signal handler races
        sigset_t allSignals;
        sigfillset(&allSignals);
        pthread_sigmask(SIG_BLOCK, &allSignals, nullptr);
        
        char buf[4096];
        struct iovec iov = { buf, sizeof(buf) };
        struct sockaddr_nl sa;
        struct msghdr msg = { &sa, sizeof(sa), &iov, 1, nullptr, 0, 0 };
        
        // Use poll() instead of select() - no fd number limitations
        struct pollfd fds[2];
        fds[0].fd = g_netlinkSocket;
        fds[0].events = POLLIN;
        fds[1].fd = g_stopEventFd;
        fds[1].events = POLLIN;
        
        while (g_monitorRunning.load(std::memory_order_acquire)) {
            // Wait for events with 1 second timeout
            int ret = poll(fds, 2, 1000);
            
            if (ret < 0) {
                if (errno == EINTR) continue;
                int savedErrno = errno;
                fprintf(stderr, "netlinkMonitorThread: poll() failed: %s\n", strerror(savedErrno));
                break;
            }
            
            // Check if we should stop (eventfd signaled)
            if (fds[1].revents & POLLIN) {
                break;
            }
            
            if (ret == 0) continue;  // Timeout, check g_monitorRunning again
            
            // Check for netlink events
            if (fds[0].revents & POLLIN) {
                ssize_t len = recvmsg(g_netlinkSocket, &msg, MSG_DONTWAIT);
                if (len < 0) {
                    if (errno == EINTR || errno == EAGAIN) continue;
                    int savedErrno = errno;
                    fprintf(stderr, "netlinkMonitorThread: recvmsg() failed: %s\n", strerror(savedErrno));
                    break;
                }
                
                // Parse netlink messages
                for (struct nlmsghdr* nh = reinterpret_cast<struct nlmsghdr*>(buf);
                     NLMSG_OK(nh, static_cast<size_t>(len));
                     nh = NLMSG_NEXT(nh, len)) {
                    
                    if (nh->nlmsg_type == NLMSG_DONE) break;
                    if (nh->nlmsg_type == NLMSG_ERROR) continue;
                    
                    // We're interested in link up/down events
                    if (nh->nlmsg_type == RTM_NEWLINK || nh->nlmsg_type == RTM_DELLINK) {
                        // Validate payload size before accessing ifinfomsg
                        if (NLMSG_PAYLOAD(nh, 0) < sizeof(struct ifinfomsg)) {
                            continue;  // Malformed message, skip
                        }
                        
                        struct ifinfomsg* ifi = reinterpret_cast<struct ifinfomsg*>(NLMSG_DATA(nh));
                        
                        // Skip loopback interface
                        if (ifi->ifi_type == ARPHRD_LOOPBACK) continue;
                        
                        bool linkUp = (ifi->ifi_flags & IFF_UP) && (ifi->ifi_flags & IFF_RUNNING);
                        fprintf(stderr, "Network link change detected: interface %d, up=%d\n", 
                                ifi->ifi_index, linkUp);
                        
                        // Check overall connectivity and invoke callback under mutex
                        // Invalidate cache INSIDE the mutex to prevent race where another
                        // thread could re-populate cache with stale data between invalidation
                        // and our re-check
                        pthread_mutex_lock(&g_callbackMutex);
                        g_networkConnectivityCacheValid.store(false, std::memory_order_relaxed);
                        if (g_networkCallback) {
                            bool isAvailable = PlatformQuirks::hasNetworkConnectivity();
                            g_networkCallback(isAvailable);
                        }
                        pthread_mutex_unlock(&g_callbackMutex);
                    }
                }
            }
            
            // Handle error conditions on fds
            if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                fprintf(stderr, "netlinkMonitorThread: netlink socket error (revents=0x%x)\n", 
                        fds[0].revents);
                break;
            }
        }
        
        return nullptr;
    }

    // The child drops privileges before reading Xauthority or connecting to X11.
    // Use the same narrow localuser grant as `xhost +SI:localuser:root`, but
    // don't depend on xhost(1) being installed on the host.
    void grantRootDisplayAccess(uid_t uid, gid_t gid, const char* originalHome) {
        if (uid == 0) return;
        const char* display = ::getenv("DISPLAY");
        X11HostAccess::GrantPlan plan;
        char reason[X11HostAccess::kMaxReason];
        if (!X11HostAccess::prepareGrant(display, ::getenv("XAUTHORITY"), originalHome, "root", plan,
                                         reason, sizeof(reason))) {
            std::fprintf(stderr, "Not granting root access to the X11 display: %s\n", reason);
            return;
        }

        // The child reports what it saw (result or failure) through this pipe.
        int reportPipe[2];
        if (pipe2(reportPipe, O_CLOEXEC) != 0) {
            reportPipe[0] = reportPipe[1] = -1;
        }

        const pid_t pid = fork();
        if (pid < 0) {
            const int error = errno;
            if (reportPipe[0] >= 0) {
                close(reportPipe[0]);
                close(reportPipe[1]);
            }
            std::fprintf(stderr, "WARNING: could not start the X11 grant helper: %s\n", strerror(error));
            return;
        }

        if (pid == 0) {
            if (reportPipe[0] >= 0) close(reportPipe[0]);
            // In particular, do not retain root's supplementary groups while
            // opening the invoking user's authority file.
            if (setgroups(0, nullptr) != 0 || setgid(gid) != 0 || setuid(uid) != 0) {
                _exit(X11HostAccess::PrivilegeDropFailed);
            }
            X11HostAccess::runGrant(plan, reportPipe[1]);
        }

        char report[X11HostAccess::kMaxReason] = {0};
        if (reportPipe[0] >= 0) {
            close(reportPipe[1]);
            size_t total = 0;
            while (total < sizeof(report) - 1) {
                const ssize_t n = read(reportPipe[0], report + total, sizeof(report) - 1 - total);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                total += static_cast<size_t>(n);
            }
            close(reportPipe[0]);
        }

        int status = 0;
        pid_t waited;
        do {
            waited = waitpid(pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0) {
            std::fprintf(stderr, "WARNING: could not wait for the X11 grant helper: %s\n", strerror(errno));
            return;
        }

        const bool granted = X11HostAccess::describeOutcome(status, report, reason, sizeof(reason));
        std::fprintf(stderr, granted ? "Granted root access to X11 display %s (%s)\n"
                                     : "WARNING: could not grant root access to X11 display %s: %s\n",
                     display, reason);
    }
}

namespace PlatformQuirks {

WindowIconSource windowIconSource() {
    // The theme only has the icon once a package installed it. An AppImage,
    // a build tree or an elevated run without XDG_DATA_DIRS falls back.
    return {QStringLiteral("rpi-imager"), QStringLiteral(":/icons/rpi-imager.svg")};
}

void applyQuirks() {
    // Log system information for remote debugging
    // This helps diagnose distro-specific issues from user reports
    struct utsname sysInfo;
    if (uname(&sysInfo) == 0) {
        std::fprintf(stderr, "Platform: %s %s (%s)\n", 
                     sysInfo.sysname, sysInfo.release, sysInfo.machine);
    }
    
    // When running as root via sudo or pkexec, ensure cache and settings directories
    // are tied to the original user, not root
    if (::geteuid() == 0) {
        // Check if we're running via sudo or pkexec
        const char* sudoUid = ::getenv("SUDO_UID");
        const char* pkexecUid = ::getenv("PKEXEC_UID");
        const char* originalUidStr = nullptr;
        const char* elevationMethod = nullptr;
        
        if (sudoUid) {
            originalUidStr = sudoUid;
            elevationMethod = "sudo";
        } else if (pkexecUid) {
            originalUidStr = pkexecUid;
            elevationMethod = "pkexec";
        }
        
        if (originalUidStr) {
            // We're running under sudo or pkexec - get the original user's information
            // Security: Use strtoul with validation instead of atoi to prevent integer overflow
            // An attacker could set SUDO_UID to a value that overflows uid_t
            char* endptr = nullptr;
            errno = 0;
            unsigned long parsedUid = std::strtoul(originalUidStr, &endptr, 10);
            
            // Validate the conversion:
            // 1. Check for conversion errors (errno set, or no digits consumed)
            // 2. Check for trailing garbage (endptr should point to '\0')
            // 3. Check for overflow (parsedUid > maximum uid_t value)
            if (errno != 0 || endptr == originalUidStr || *endptr != '\0' ||
                parsedUid > static_cast<unsigned long>(static_cast<uid_t>(-1))) {
                std::fprintf(stderr, "WARNING: Invalid UID value in environment: %s\n", originalUidStr);
                return;  // Don't proceed with invalid UID
            }
            
            uid_t originalUid = static_cast<uid_t>(parsedUid);
            
            // Use getpwuid_r for thread safety - getpwuid returns static buffer
            // that could be overwritten by another thread
            struct passwd pwBuf;
            struct passwd* pwResult = nullptr;
            char pwStrBuf[4096];  // Buffer for string fields (name, dir, shell, etc.)
            
            int pwErr = getpwuid_r(originalUid, &pwBuf, pwStrBuf, sizeof(pwStrBuf), &pwResult);
            if (pwErr != 0 || pwResult == nullptr) {
                std::fprintf(stderr, "WARNING: Could not retrieve user info for UID %lu: %s\n",
                             parsedUid, pwErr != 0 ? strerror(pwErr) : "user not found");
                return;
            }
            
            // Use pwResult (== &pwBuf) for the retrieved data
            if (pwResult->pw_dir) {
                // Use C-style strings since this happens before Qt is fully initialized
                char xdgCacheHome[512];
                char xdgConfigHome[512];
                char xdgDataHome[512];
                char xdgRuntimeDir[512];
                
                std::snprintf(xdgCacheHome, sizeof(xdgCacheHome), "%s/.cache", pwResult->pw_dir);
                std::snprintf(xdgConfigHome, sizeof(xdgConfigHome), "%s/.config", pwResult->pw_dir);
                std::snprintf(xdgDataHome, sizeof(xdgDataHome), "%s/.local/share", pwResult->pw_dir);
                std::snprintf(xdgRuntimeDir, sizeof(xdgRuntimeDir), "/run/user/%s", originalUidStr);
                
                std::fprintf(stderr, "Running as root via %s\n", elevationMethod);
                std::fprintf(stderr, "Original user: %s\n", pwResult->pw_name);
                std::fprintf(stderr, "Original UID: %s\n", originalUidStr);
                std::fprintf(stderr, "Original home directory: %s\n", pwResult->pw_dir);
                
                // Override HOME to point to the original user's home directory
                // This ensures QStandardPaths and QSettings use the correct user's directories
                ::setenv("HOME", pwResult->pw_dir, 1);
                
                // Set XDG environment variables to ensure proper directory usage
                // Qt respects XDG Base Directory specification on Linux
                ::setenv("XDG_CACHE_HOME", xdgCacheHome, 1);
                ::setenv("XDG_CONFIG_HOME", xdgConfigHome, 1);
                ::setenv("XDG_DATA_HOME", xdgDataHome, 1);
                
                // Set XDG_RUNTIME_DIR to point to the original user's runtime directory
                // This is crucial for D-Bus session bus communication
                ::setenv("XDG_RUNTIME_DIR", xdgRuntimeDir, 1);
                
                // Try to construct the D-Bus session bus address from the original user's runtime directory
                // This is needed for XDG Desktop Portal (file dialogs), suspend inhibitor, and other D-Bus services
                char dbusSessionAddress[1024];
                std::snprintf(dbusSessionAddress, sizeof(dbusSessionAddress), 
                             "unix:path=%s/bus", xdgRuntimeDir);
                ::setenv("DBUS_SESSION_BUS_ADDRESS", dbusSessionAddress, 1);
                
                // Preserve display-related environment variables from sudo/pkexec
                // These are needed for xdg-open and other GUI operations
                
                // First, check if these are already in the environment (common with sudo)
                const char* currentDisplay = ::getenv("DISPLAY");
                const char* currentXauthority = ::getenv("XAUTHORITY");
                const char* currentWaylandDisplay = ::getenv("WAYLAND_DISPLAY");
                
                // If not found, try to detect from the user's active session
                // For X11, common display values are :0, :1, etc.
                // For Wayland, common values are wayland-0, wayland-1, etc.
                if (!currentDisplay && !currentWaylandDisplay) {
                    // Try to find X11 socket in /tmp/.X11-unix/
                    // This is a common location for X11 display sockets
                    if (access("/tmp/.X11-unix/X0", F_OK) == 0) {
                        ::setenv("DISPLAY", ":0", 1);
                        std::fprintf(stderr, "Detected X11 display socket, set DISPLAY to: :0\n");
                    }
                    
                    // Scan XDG_RUNTIME_DIR for a Wayland compositor socket
                    // Sway, nested compositors, and multi-seat setups may use
                    // wayland-1 or higher, not just wayland-0
                    namespace fs = std::filesystem;
                    try {
                        for (const auto& entry : fs::directory_iterator(xdgRuntimeDir)) {
                            auto name = entry.path().filename().string();
                            if (name.starts_with("wayland-") && !name.ends_with(".lock") &&
                                entry.is_socket()) {
                                ::setenv("WAYLAND_DISPLAY", name.c_str(), 1);
                                std::fprintf(stderr, "Detected Wayland socket, set WAYLAND_DISPLAY to: %s\n",
                                            name.c_str());
                                break;
                            }
                        }
                    } catch (const fs::filesystem_error&) {}
                } else {
                    // Display variables already set, just log them
                    if (currentDisplay) {
                        std::fprintf(stderr, "DISPLAY already set to: %s\n", currentDisplay);
                    }
                    if (currentWaylandDisplay) {
                        std::fprintf(stderr, "WAYLAND_DISPLAY already set to: %s\n", currentWaylandDisplay);
                    }
                }
                
                // For XAUTHORITY, if not set, try common locations
                if (!currentXauthority) {
                    // Common location is ~/.Xauthority
                    char xauthorityPath[512];
                    std::snprintf(xauthorityPath, sizeof(xauthorityPath), 
                                 "%s/.Xauthority", pwResult->pw_dir);
                    if (access(xauthorityPath, R_OK) == 0) {
                        ::setenv("XAUTHORITY", xauthorityPath, 1);
                        std::fprintf(stderr, "Set XAUTHORITY to: %s\n", xauthorityPath);
                    } else {
                        std::fprintf(stderr, "Note: XAUTHORITY not found, X11 apps may have permission issues\n");
                    }
                } else {
                    std::fprintf(stderr, "XAUTHORITY already set to: %s\n", currentXauthority);
                }
                
                // If an X11 display is available, grant root access to it.
                // This runs as the original user (who owns the display session)
                // and must happen after DISPLAY and XAUTHORITY are configured.
                if (::getenv("DISPLAY")) {
                    grantRootDisplayAccess(originalUid, pwResult->pw_gid, pwResult->pw_dir);
                }
                
                std::fprintf(stderr, "Set HOME to: %s\n", pwResult->pw_dir);
                std::fprintf(stderr, "Set XDG_CACHE_HOME to: %s\n", xdgCacheHome);
                std::fprintf(stderr, "Set XDG_CONFIG_HOME to: %s\n", xdgConfigHome);
                std::fprintf(stderr, "Set XDG_DATA_HOME to: %s\n", xdgDataHome);
                std::fprintf(stderr, "Set XDG_RUNTIME_DIR to: %s\n", xdgRuntimeDir);
                std::fprintf(stderr, "Set DBUS_SESSION_BUS_ADDRESS to: %s\n", dbusSessionAddress);
            } else {
                std::fprintf(stderr, "WARNING: Could not retrieve original user information for UID: %s\n", originalUidStr);
            }
        }
    }
}

namespace {
    // Sound files in order of preference (various distro locations)
    static const char* const SOUND_FILES[] = {
        "/usr/share/sounds/freedesktop/stereo/complete.oga",       // Freedesktop (RPi OS, Debian, Fedora)
        "/usr/share/sounds/freedesktop/stereo/bell.oga",           // Freedesktop fallback
        "/usr/share/sounds/Yaru/stereo/complete.oga",              // Ubuntu Yaru theme
        "/usr/share/sounds/ocean/stereo/completion.oga",           // KDE Ocean theme
        "/usr/share/sounds/gnome/default/alerts/glass.ogg",        // GNOME legacy
        nullptr
    };
    
    // Find the first available sound file (cached, thread-safe)
    // Falls back to extracting a bundled chime from Qt resources if no system sound exists.
    static const char* findSoundFile() {
        static const char* cachedSoundFile = nullptr;
        static std::once_flag soundFileOnce;

        std::call_once(soundFileOnce, []() {
            // 1. Try system sound files
            for (int i = 0; SOUND_FILES[i] != nullptr; i++) {
                if (access(SOUND_FILES[i], R_OK) == 0) {
                    cachedSoundFile = SOUND_FILES[i];
                    return;
                }
            }

            // 2. Extract bundled fallback chime to a temp file.
            //    Use a random UUID in filename to avoid symlink attacks
            //    (rpi-imager runs as root via pkexec, so temp file security matters).
            QFile bundled(":/sounds/chime.wav");
            if (bundled.exists()) {
                static QString tempPath = QDir::tempPath()
                    + QString("/rpi-imager-chime-%1.wav").arg(
                        QUuid::createUuid().toString(QUuid::WithoutBraces));

                // Remove any pre-existing file or symlink at this path
                QFile::remove(tempPath);

                if (bundled.copy(tempPath)) {
                    QFile::setPermissions(tempPath,
                        QFileDevice::ReadOwner | QFileDevice::WriteOwner);
                    // static storage ensures pathBytes outlives the lambda so constData() remains valid
                    static QByteArray pathBytes = tempPath.toLocal8Bit();
                    cachedSoundFile = pathBytes.constData();
                    qDebug() << "Using bundled fallback chime:" << tempPath;

                    // Clean up temp file on application exit
                    std::atexit([]() { QFile::remove(tempPath); });
                }
            }
        });
        return cachedSoundFile;
    }
    
    // Command availability cache to avoid repeated PATH searches
    enum class AudioCommand {
        CanberraGtkPlay,
        PwPlay,
        Aplay,
        Pactl,
        Beep,
        COUNT
    };
    
    // Thread-safe command availability cache using std::call_once per command
    static std::once_flag commandOnceFlags[static_cast<int>(AudioCommand::COUNT)];
    static bool commandExistsResult[static_cast<int>(AudioCommand::COUNT)] = {false};
    
    static bool commandExists(AudioCommand cmd) {
        int idx = static_cast<int>(cmd);
        std::call_once(commandOnceFlags[idx], [idx, cmd]() {
            const char* cmdName = nullptr;
            switch (cmd) {
                case AudioCommand::CanberraGtkPlay: cmdName = "canberra-gtk-play"; break;
                case AudioCommand::PwPlay: cmdName = "pw-play"; break;
                case AudioCommand::Aplay: cmdName = "aplay"; break;
                case AudioCommand::Pactl: cmdName = "pactl"; break;
                case AudioCommand::Beep: cmdName = "beep"; break;
                default: return;
            }
            commandExistsResult[idx] = !QStandardPaths::findExecutable(QString::fromLatin1(cmdName)).isEmpty();
        });
        return commandExistsResult[idx];
    }
}

bool isBeepAvailable() {
    // canberra-gtk-play uses the system sound theme - no file needed
    if (commandExists(AudioCommand::CanberraGtkPlay)) {
        return true;
    }
    
    // Other mechanisms need a sound file
    const char* soundFile = findSoundFile();
    if (soundFile) {
        if (commandExists(AudioCommand::PwPlay) || 
            commandExists(AudioCommand::Aplay) || 
            commandExists(AudioCommand::Pactl)) {
            return true;
        }
    }
    
    // PC speaker beep - no dependencies
    if (commandExists(AudioCommand::Beep)) {
        return true;
    }
    
    qDebug() << "No beep mechanism available on this Linux system";
    return false;
}

void beep() {
    // 1. canberra-gtk-play (XDG Sound Theme - best option, uses system theme)
    if (commandExists(AudioCommand::CanberraGtkPlay)) {
        if (QProcess::execute("canberra-gtk-play", {"--id=complete"}) == 0) {
            return;
        }
    }
    
    // Find a sound file for the remaining mechanisms (result is cached)
    const char* soundFile = findSoundFile();
    
    if (soundFile) {
        // 2. pw-play (PipeWire - default on modern distros including Raspberry Pi OS)
        if (commandExists(AudioCommand::PwPlay)) {
            if (QProcess::execute("pw-play", {soundFile}) == 0) {
                return;
            }
        }
        
        // 3. aplay (ALSA - widely available, but only supports WAV)
        if (commandExists(AudioCommand::Aplay)) {
            if (QProcess::execute("aplay", {"-q", soundFile}) == 0) {
                return;
            }
        }
        
        // 4. pactl (PulseAudio - legacy systems)
        if (commandExists(AudioCommand::Pactl)) {
            if (QProcess::execute("pactl", {"upload-sample", soundFile, "imager-beep"}) == 0) {
                QProcess::execute("pactl", {"play-sample", "imager-beep"});
                return;
            }
        }
    }
    
    // 5. PC speaker beep command
    if (commandExists(AudioCommand::Beep)) {
        if (QProcess::execute("beep", {}) == 0) {
            return;
        }
    }
    
    // 6. System bell via echo (rarely works in GUI environments, but worth trying)
    QProcess::execute("echo", {"-e", "\\a"});
    
    qDebug() << "Beep requested but no suitable audio mechanism found on this Linux system";
}

// Helper to validate network interface names for safe path construction
// Linux interface names can contain: letters, digits, hyphens, underscores, and dots
// but must not start with a dot or contain path traversal sequences
static bool isValidInterfaceName(const QString& name) {
    if (name.isEmpty() || name.length() > 15) {  // IFNAMSIZ is 16 including null
        return false;
    }
    // Must not start with dot (hidden files, path traversal)
    if (name.startsWith('.')) {
        return false;
    }
    // Check each character is allowed
    for (const QChar& c : name) {
        char ch = c.toLatin1();
        bool isAlnum = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || 
                       (ch >= '0' && ch <= '9');
        bool isAllowedSpecial = (ch == '-' || ch == '_' || ch == '.');
        if (!isAlnum && !isAllowedSpecial) {
            return false;
        }
    }
    return true;
}

bool hasNetworkConnectivity() {
    // The cache is only as good as whatever invalidates it, and that is the
    // netlink monitor. Without one running -- embedded mode never starts it --
    // a cached "offline" taken before a slow PHY had its link stood for good,
    // so the link coming up was never seen. Unmonitored, read it fresh.
    if (g_monitorRunning.load(std::memory_order_acquire)
        && g_networkConnectivityCacheValid.load(std::memory_order_relaxed)) {
        return g_cachedNetworkConnectivity.load(std::memory_order_relaxed);
    }
    
    // Check multiple indicators of network connectivity on Linux
    
    // Method 1: Check if any network interface (other than loopback) is up
    // This is fast (sysfs read) and avoids spawning processes
    QDir sysNet("/sys/class/net");
    if (sysNet.exists()) {
        QStringList interfaces = sysNet.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QString &iface : interfaces) {
            if (iface == "lo") continue; // Skip loopback
            
            // Security: Validate interface name to prevent path traversal attacks
            // A malicious interface name like "../../../etc/passwd" could read arbitrary files
            if (!isValidInterfaceName(iface)) {
                qWarning() << "Skipping invalid interface name:" << iface;
                continue;
            }
            
            // Check if interface is up
            QFile operstate(QString("/sys/class/net/%1/operstate").arg(iface));
            if (operstate.open(QIODevice::ReadOnly)) {
                QString state = QString::fromLatin1(operstate.readAll()).trimmed();
                operstate.close();
                if (state == "up") {
                    // Interface is up - cache and return
                    g_cachedNetworkConnectivity.store(true, std::memory_order_relaxed);
                    g_networkConnectivityCacheValid.store(true, std::memory_order_relaxed);
                    return true;
                }
            }
        }
    }
    
    // Method 2: Check NetworkManager (if available)
    // Only spawn nmcli if sysfs check didn't find connectivity
    // This is expensive (process spawn) so we do it last
    static std::once_flag nmcliOnce;
    static bool nmcliAvailable = false;
    std::call_once(nmcliOnce, []() {
        nmcliAvailable = !QStandardPaths::findExecutable("nmcli").isEmpty();
    });
    
    if (nmcliAvailable) {
        QProcess nmcli;
        nmcli.start("nmcli", QStringList() << "networking" << "connectivity" << "check");
        if (nmcli.waitForFinished(1000)) {
            QString output = QString::fromLatin1(nmcli.readAllStandardOutput()).trimmed();
            if (output == "full" || output == "limited") {
                g_cachedNetworkConnectivity.store(true, std::memory_order_relaxed);
                g_networkConnectivityCacheValid.store(true, std::memory_order_relaxed);
                return true;
            }
        }
    }
    
    // No connectivity found - cache the result
    g_cachedNetworkConnectivity.store(false, std::memory_order_relaxed);
    g_networkConnectivityCacheValid.store(true, std::memory_order_relaxed);
    return false;
}

bool isNetworkReady() {
    // First check basic connectivity
    if (!hasNetworkConnectivity()) {
        return false;
    }
    
    // Check if systemd-timesyncd has synchronized time
    // This is important for embedded systems where the RTC might not be set
    // systemd-timesyncd updates the timestamp of /var/lib/systemd/timesync/clock when synced
    QFile clockFile("/var/lib/systemd/timesync/clock");
    QFile timesyncBinary("/lib/systemd/systemd-timesyncd");
    
    // Without systemd-timesyncd nothing will ever say the clock is synced,
    // and waiting for it would leave the OS list empty for good. But the
    // clock may still be 1970 on a board with no RTC battery, and every
    // certificate would then be not yet valid; so believe it only if it is no
    // earlier than the source Imager was built from.
    if (!timesyncBinary.exists()) {
        const long long floorSecs = g_clockFloorSecs.load(std::memory_order_relaxed);
        if (floorSecs > 0 && QDateTime::currentSecsSinceEpoch() < floorSecs) {
            qDebug() << "Clock reads" << QDateTime::currentDateTimeUtc()
                     << "- earlier than this build's source, so not yet set";
            return false;
        }
        return true;
    }
    
    // If clock file doesn't exist yet, time hasn't been synced
    if (!clockFile.exists()) {
        qDebug() << "systemd-timesyncd clock file does not exist - time not yet synchronized";
        return false;
    }
    
    // Check if clock file has been updated after the timesync binary was installed
    // This indicates that time synchronization has occurred
    QFileInfo clockInfo(clockFile);
    QFileInfo binaryInfo(timesyncBinary);
    
    bool timeIsSynced = clockInfo.lastModified() > binaryInfo.lastModified();
    if (!timeIsSynced) {
        qDebug() << "systemd-timesyncd has not yet synchronized time";
    }
    
    return timeIsSynced;
}

void setClockFloor(long long epochSecs) {
    g_clockFloorSecs.store(epochSecs, std::memory_order_relaxed);
}

void startNetworkMonitoring(NetworkStatusCallback callback) {
    // Stop any existing monitoring
    stopNetworkMonitoring();

    // Whatever was cached before this point had nothing watching it.
    g_networkConnectivityCacheValid.store(false, std::memory_order_relaxed);

    // Set callback under mutex
    pthread_mutex_lock(&g_callbackMutex);
    g_networkCallback = callback;
    pthread_mutex_unlock(&g_callbackMutex);
    
    // Create netlink socket for routing/link messages
    // Use SOCK_CLOEXEC to prevent fd leak to child processes after fork/exec
    g_netlinkSocket = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (g_netlinkSocket < 0) {
        int savedErrno = errno;
        fprintf(stderr, "Failed to create netlink socket: %s (errno %d)\n", strerror(savedErrno), savedErrno);
        return;
    }
    
    // Bind to multicast group for link changes
    struct sockaddr_nl addr = {};
    addr.nl_family = AF_NETLINK;
    addr.nl_groups = RTMGRP_LINK;  // Subscribe to link up/down events
    
    if (bind(g_netlinkSocket, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        int savedErrno = errno;
        fprintf(stderr, "Failed to bind netlink socket: %s (errno %d)\n", strerror(savedErrno), savedErrno);
        close(g_netlinkSocket);
        g_netlinkSocket = -1;
        return;
    }
    
    // Create eventfd to signal thread to stop
    // eventfd is more efficient than pipe (single fd, 8-byte counter, lighter weight)
    // EFD_CLOEXEC prevents fd leak to child processes
    g_stopEventFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (g_stopEventFd < 0) {
        int savedErrno = errno;
        fprintf(stderr, "Failed to create stop eventfd: %s (errno %d)\n", strerror(savedErrno), savedErrno);
        close(g_netlinkSocket);
        g_netlinkSocket = -1;
        return;
    }
    
    // Start monitoring thread
    g_monitorRunning.store(true, std::memory_order_release);
    
    // Create thread with explicit attributes for better control
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);
    
    int err = pthread_create(&g_monitorThread, &attr, netlinkMonitorThread, nullptr);
    pthread_attr_destroy(&attr);
    
    if (err != 0) {
        fprintf(stderr, "Failed to create monitor thread: %s (errno %d)\n", strerror(err), err);
        close(g_netlinkSocket);
        g_netlinkSocket = -1;
        close(g_stopEventFd);
        g_stopEventFd = -1;
        g_monitorRunning.store(false, std::memory_order_release);
        return;
    }
    
    fprintf(stderr, "Network monitoring started (netlink + poll)\n");
}

void stopNetworkMonitoring() {
    if (g_monitorRunning.load(std::memory_order_acquire)) {
        g_monitorRunning.store(false, std::memory_order_release);
        
        // Signal thread to stop via eventfd
        // Write any non-zero value to wake up poll()
        if (g_stopEventFd >= 0) {
            uint64_t val = 1;
            ssize_t written = write(g_stopEventFd, &val, sizeof(val));
            (void)written;  // Ignore errors - thread will exit on timeout anyway
        }
        
        // Wait for thread to finish
        pthread_join(g_monitorThread, nullptr);
        
        // Clean up file descriptors
        if (g_netlinkSocket >= 0) {
            close(g_netlinkSocket);
            g_netlinkSocket = -1;
        }
        if (g_stopEventFd >= 0) {
            close(g_stopEventFd);
            g_stopEventFd = -1;
        }
        
        fprintf(stderr, "Network monitoring stopped\n");
    }
    
    // Clear callback under mutex to prevent race with monitor thread
    pthread_mutex_lock(&g_callbackMutex);
    g_networkCallback = nullptr;
    pthread_mutex_unlock(&g_callbackMutex);
}

void bringWindowToForeground(void* windowHandle) {
    // No-op on Linux - window management is handled by the window manager
    // and applications cannot force themselves to the foreground
    Q_UNUSED(windowHandle);
}

bool hasElevatedPrivileges() {
    // Check if running as root (UID 0)
    return ::geteuid() == 0;
}

void attachConsole() {
    // No-op on Linux - console is already available
}

const char* getBundlePath() {
    // Prefer $APPIMAGE (set by AppImage runtime) so that pkexec re-launches
    // the AppImage wrapper rather than the unpacked binary inside it.
    const char* appimage = ::getenv("APPIMAGE");
    if (appimage)
        return appimage;

    // Fallback: resolve our own executable path. This covers native (non-AppImage)
    // installs so that self-elevation via tryElevate() works for any packaging.
    // Not cached: /proc/self/exe can change to "(deleted)" after a package upgrade,
    // and we'd rather return null than a stale path.
    static thread_local char resolved[PATH_MAX];
    ssize_t len = ::readlink("/proc/self/exe", resolved, sizeof(resolved) - 1);
    if (len <= 0)
        return nullptr;
    resolved[len] = '\0';

    // After a package upgrade, the kernel appends " (deleted)" to the target.
    // Treat that as unavailable rather than passing a bogus path to pkexec.
    if (strstr(resolved, " (deleted)"))
        return nullptr;

    return resolved;
}

bool isElevatableBundle() {
    const char* path = getBundlePath();
    // Sanity check: verify the file actually exists
    return path && access(path, F_OK) == 0;
}

// Internal helper to generate unique policy filename
static bool generatePolkitPolicyFilename(const char* appImagePath, char* buffer, size_t bufferSize) {
    if (!appImagePath || !buffer || bufferSize < 64) {
        return false;
    }
    
    // Generate a hash of the AppImage path to create a unique filename
    // This ensures each AppImage location gets its own policy file
    QByteArray pathBytes(appImagePath);
    QByteArray hash = QCryptographicHash::hash(pathBytes, QCryptographicHash::Md5).toHex();
    
    // Create filename: com.raspberrypi.rpi-imager.appimage-HASH.policy
    int written = std::snprintf(buffer, bufferSize, 
        "com.raspberrypi.rpi-imager.appimage-%s.policy",
        hash.left(12).constData());  // Use first 12 chars of hash
    
    return written > 0 && static_cast<size_t>(written) < bufferSize;
}

// Internal helper to XML-escape a string for safe embedding in XML content
static QString xmlEscape(const QString& input) {
    QString result;
    result.reserve(input.size() + 16);  // Reserve a bit extra for escapes
    
    for (const QChar& c : input) {
        uint16_t codepoint = c.unicode();
        switch (codepoint) {
            case '&':  result += QStringLiteral("&amp;");  break;
            case '<':  result += QStringLiteral("&lt;");   break;
            case '>':  result += QStringLiteral("&gt;");   break;
            case '"':  result += QStringLiteral("&quot;"); break;
            case '\'': result += QStringLiteral("&apos;"); break;
            default:
                // Also escape control characters (except tab, newline, carriage return)
                if (codepoint < 0x20 && c != '\t' && c != '\n' && c != '\r') {
                    result += QString("&#x%1;").arg(codepoint, 0, 16);
                } else {
                    result += c;
                }
                break;
        }
    }
    return result;
}

// Test API for unit testing internal functions
//
// These two decide the content and the name of a polkit policy file, which is
// what grants pkexec the right to run this binary as root. They are pure and
// worth pinning: an escaping mistake puts attacker-influenced text into a
// privilege-granting document, and a filename mistake either collides with
// another AppImage's policy or writes outside the actions directory.
// Defined further down, beside unmountDisk which is its only caller.
static bool mountIsOnDevice(const char* devicePath, const char* mountSource);

// Defined beside tryElevate, its only caller.
static QStringList buildElevationCommand(const QString& bundlePath,
                                         const QStringList& userArgs);

// Defined beside openUrlAsOriginalUser, their only caller.
static uid_t resolveOriginalUid(const char* pkexecUid, const char* sudoUid,
                                uid_t realUid, uid_t effectiveUid);
static QStringList buildOpenUrlAsUserArgs(const QString& username,
                                          const QProcessEnvironment& env,
                                          const QString& url,
                                          const QString& userHome);

#ifdef PLATFORMQUIRKS_ENABLE_TEST_API
namespace TestAPI {
    QString xmlEscape(const QString& input) { return ::PlatformQuirks::xmlEscape(input); }

    bool generatePolkitPolicyFilename(const char* appImagePath, char* buffer, size_t bufferSize)
    {
        return ::PlatformQuirks::generatePolkitPolicyFilename(appImagePath, buffer, bufferSize);
    }

    bool mountIsOnDevice(const char* devicePath, const char* mountSource)
    {
        return ::PlatformQuirks::mountIsOnDevice(devicePath, mountSource);
    }

    QStringList buildElevationCommand(const QString& bundlePath,
                                      const QStringList& userArgs)
    {
        return ::PlatformQuirks::buildElevationCommand(bundlePath, userArgs);
    }

    unsigned int resolveOriginalUid(const char* pkexecUid, const char* sudoUid,
                                    unsigned int realUid, unsigned int effectiveUid)
    {
        return ::PlatformQuirks::resolveOriginalUid(pkexecUid, sudoUid, realUid, effectiveUid);
    }

    QStringList buildOpenUrlAsUserArgs(const QString& username,
                                       const QProcessEnvironment& env,
                                       const QString& url,
                                       const QString& userHome)
    {
        return ::PlatformQuirks::buildOpenUrlAsUserArgs(username, env, url, userHome);
    }
}
#endif

// Polkit action directories in order of preference:
// - /etc/polkit-1/actions/ is the local override location (writable on immutable distros)
// - /usr/share/polkit-1/actions/ is the vendor location (read-only on immutable distros)
static const char* const POLKIT_ACTIONS_DIRS[] = {
    "/etc/polkit-1/actions",
    "/usr/share/polkit-1/actions",
    nullptr
};

// Internal helper to check if a polkit policy exists that authorizes pkexec
// to run the given binary path. Scans all .policy files in the standard polkit
// action directories for a matching exec.path annotation.
static bool hasPolkitPolicyForPath(const char* binaryPath) {
    if (!binaryPath) {
        return false;
    }

    // Build the search string: the exec.path annotation matching our binary
    QString escapedPath = xmlEscape(QString::fromUtf8(binaryPath));
    QByteArray searchString = QString("org.freedesktop.policykit.exec.path\">%1</annotate>")
        .arg(escapedPath).toUtf8();

    for (int i = 0; POLKIT_ACTIONS_DIRS[i]; i++) {
        QDir dir(POLKIT_ACTIONS_DIRS[i]);
        if (!dir.exists())
            continue;

        const QStringList policyFiles = dir.entryList(
            QStringList() << QStringLiteral("*.policy"), QDir::Files);
        for (const QString& filename : policyFiles) {
            QFile policyFile(dir.filePath(filename));
            if (!policyFile.open(QIODevice::ReadOnly))
                continue;

            QByteArray content = policyFile.readAll();
            policyFile.close();

            if (content.contains(searchString))
                return true;
        }
    }

    return false;
}

bool hasElevationPolicyInstalled() {
    const char* bundlePath = getBundlePath();
    if (!bundlePath) {
        return false;
    }
    return hasPolkitPolicyForPath(bundlePath);
}

// Internal helper to remove stale polkit policy files left behind when the
// AppImage was moved, renamed, or deleted. Called during policy installation
// (which runs as root) so we have write access to the polkit directories.
// Only touches files matching our naming convention (com.raspberrypi.rpi-imager.appimage-*.policy).
static void cleanupStalePolkitPolicies(const char* currentPath) {
    const QByteArray execPathTag("org.freedesktop.policykit.exec.path\">");
    const QByteArray closeTag("</annotate>");

    for (int i = 0; POLKIT_ACTIONS_DIRS[i]; i++) {
        QDir dir(POLKIT_ACTIONS_DIRS[i]);
        if (!dir.exists())
            continue;

        const QStringList policyFiles = dir.entryList(
            QStringList() << QStringLiteral("com.raspberrypi.rpi-imager.appimage-*.policy"),
            QDir::Files);

        for (const QString& filename : policyFiles) {
            QString fullPath = dir.filePath(filename);
            QFile file(fullPath);
            if (!file.open(QIODevice::ReadOnly))
                continue;

            QByteArray content = file.readAll();
            file.close();

            // Extract the exec.path value from the policy XML
            int tagStart = content.indexOf(execPathTag);
            if (tagStart < 0)
                continue;
            tagStart += execPathTag.size();
            int tagEnd = content.indexOf(closeTag, tagStart);
            if (tagEnd < 0)
                continue;

            QByteArray referencedPath = content.mid(tagStart, tagEnd - tagStart).trimmed();
            if (referencedPath.isEmpty())
                continue;

            // Keep the policy if it references the current AppImage path
            if (currentPath && referencedPath == currentPath)
                continue;

            // Remove if the referenced binary no longer exists
            struct stat st;
            if (stat(referencedPath.constData(), &st) != 0) {
                if (QFile::remove(fullPath)) {
                    std::fprintf(stderr, "Removed stale polkit policy: %s (target %s no longer exists)\n",
                                 qPrintable(fullPath), referencedPath.constData());
                }
            }
        }
    }
}

// Internal helper to install polkit policy for a specific path
static bool installPolkitPolicyForPath(const char* appImagePath) {
    if (!appImagePath || ::geteuid() != 0) {
        return false;
    }
    
    // Verify the AppImage path exists and is a regular file
    struct stat st;
    if (stat(appImagePath, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    
    // Security: Validate the path doesn't contain suspicious characters
    // that could be used for XML injection attacks
    QString pathStr = QString::fromUtf8(appImagePath);
    
    // Reject paths with null bytes (could truncate strings in C code)
    if (pathStr.contains(QChar('\0'))) {
        // Log the path length and first portion for debugging (don't log full path - could be malicious)
        std::fprintf(stderr, "Security: Rejecting AppImage path with embedded null byte (length=%d, prefix=%.50s...)\n",
                     static_cast<int>(strlen(appImagePath)), appImagePath);
        return false;
    }

    // Clean up stale policy files from previous AppImage locations before installing the new one
    cleanupStalePolkitPolicies(appImagePath);

    char policyFilename[256];
    if (!generatePolkitPolicyFilename(appImagePath, policyFilename, sizeof(policyFilename))) {
        return false;
    }
    
    // Find a writable polkit actions directory
    // Prefer /etc/ (local overrides) over /usr/share/ (vendor, read-only on immutable distros)
    const char* targetDir = nullptr;
    for (int i = 0; POLKIT_ACTIONS_DIRS[i]; i++) {
        struct stat dirSt;
        if (stat(POLKIT_ACTIONS_DIRS[i], &dirSt) == 0 && S_ISDIR(dirSt.st_mode)) {
            targetDir = POLKIT_ACTIONS_DIRS[i];
            break;
        }
    }

    // If no directory exists, try to create the preferred one (with parent)
    if (!targetDir) {
        if (mkdir("/etc/polkit-1", 0755) != 0 && errno != EEXIST) {
            std::fprintf(stderr, "Failed to create /etc/polkit-1: %s\n", strerror(errno));
            return false;
        }
        if (mkdir("/etc/polkit-1/actions", 0755) == 0 || errno == EEXIST) {
            targetDir = "/etc/polkit-1/actions";
        } else {
            std::fprintf(stderr, "Failed to create /etc/polkit-1/actions: %s\n", strerror(errno));
            return false;
        }
    }

    char policyPath[512];
    std::snprintf(policyPath, sizeof(policyPath), "%s/%s", targetDir, policyFilename);

    // Generate unique action ID based on path hash
    QByteArray pathBytes(appImagePath);
    QByteArray hash = QCryptographicHash::hash(pathBytes, QCryptographicHash::Md5).toHex();
    QString actionId = QString("com.raspberrypi.rpi-imager.appimage.%1").arg(QString::fromUtf8(hash.left(12)));
    
    // Security: XML-escape the AppImage path to prevent XML injection attacks
    // An attacker-controlled path like "</annotate><evil>..." could break the XML
    QString escapedPath = xmlEscape(pathStr);
    
    // Create policy XML with escaped path
    QString policyContent = QString(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE policyconfig PUBLIC\n"
        " \"-//freedesktop//DTD PolicyKit Policy Configuration 1.0//EN\"\n"
        " \"http://www.freedesktop.org/standards/PolicyKit/1.0/policyconfig.dtd\">\n"
        "<policyconfig>\n"
        "  <vendor>Raspberry Pi Ltd</vendor>\n"
        "  <vendor_url>https://www.raspberrypi.com/</vendor_url>\n"
        "  <action id=\"%1\">\n"
        "    <description>Run Raspberry Pi Imager</description>\n"
        "    <message>Authentication is required to run Raspberry Pi Imager</message>\n"
        "    <icon_name>rpi-imager</icon_name>\n"
        "    <defaults>\n"
        "      <allow_any>auth_admin</allow_any>\n"
        "      <allow_inactive>auth_admin</allow_inactive>\n"
        "      <allow_active>auth_admin</allow_active>\n"
        "    </defaults>\n"
        "    <annotate key=\"org.freedesktop.policykit.exec.path\">%2</annotate>\n"
        "    <annotate key=\"org.freedesktop.policykit.exec.allow_gui\">true</annotate>\n"
        "  </action>\n"
        "</policyconfig>\n"
    ).arg(actionId, escapedPath);
    
    // Write policy file
    // O_CLOEXEC prevents fd leak to child processes after fork/exec
    int fd = open(policyPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        int savedErrno = errno;
        std::fprintf(stderr, "Failed to create policy file %s: %s\n", policyPath, strerror(savedErrno));
        return false;
    }
    
    QByteArray contentBytes = policyContent.toUtf8();
    ssize_t written = write(fd, contentBytes.constData(), static_cast<size_t>(contentBytes.size()));
    
    if (written < 0 || static_cast<size_t>(written) != static_cast<size_t>(contentBytes.size())) {
        int savedErrno = errno;
        std::fprintf(stderr, "Failed to write policy file: %s\n", strerror(savedErrno));
        close(fd);
        unlink(policyPath);
        return false;
    }
    
    // fsync to ensure data is flushed to disk before close
    // This prevents data loss if system crashes immediately after
    // Also sync the parent directory to ensure the directory entry is persisted
    if (fsync(fd) != 0) {
        int savedErrno = errno;
        std::fprintf(stderr, "Failed to fsync policy file: %s\n", strerror(savedErrno));
        close(fd);
        unlink(policyPath);
        return false;
    }
    
    close(fd);
    
    // fsync parent directory to ensure the directory entry is persisted
    // This is often overlooked but necessary for full durability
    int dirFd = open(targetDir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd >= 0) {
        fsync(dirFd);
        close(dirFd);
    }
    
    return true;
}

bool installElevationPolicy() {
    const char* bundlePath = getBundlePath();
    return bundlePath ? installPolkitPolicyForPath(bundlePath) : false;
}

bool launchDetached(const QString& program, const QStringList& arguments) {
    // Use double-fork pattern to create a fully detached process
    // that will outlive the parent and not become a zombie.
    //
    // Note: We do NOT call setsid() because that would create a new session
    // and break D-Bus/display connections needed for GUI applications.
    //
    // A close-on-exec status pipe lets the parent learn whether the
    // grandchild's execv() actually succeeded. The parent waits on the first
    // child, which exits the moment it has forked the grandchild — long before
    // exec runs — so without this pipe a missing or unrunnable program would
    // still look like success, and callers (e.g. ImageWriter::openUrl) would
    // never reach their fallback paths. On a successful exec the write end is
    // closed automatically (FD_CLOEXEC) and the parent's read returns EOF; on
    // failure the grandchild writes errno before exiting.

    int statusPipe[2];
    if (pipe(statusPipe) != 0) {
        qWarning() << "launchDetached: pipe failed:" << strerror(errno);
        return false;
    }
    fcntl(statusPipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(statusPipe[1], F_SETFD, FD_CLOEXEC);

    pid_t pid = fork();

    if (pid < 0) {
        qWarning() << "launchDetached: fork failed:" << strerror(errno);
        close(statusPipe[0]);
        close(statusPipe[1]);
        return false;
    }

    if (pid == 0) {
        // First child - only the grandchild writes to the pipe, so drop the
        // read end here, then fork again to fully detach.
        close(statusPipe[0]);

        pid_t pid2 = fork();

        if (pid2 < 0) {
            _exit(1);
        }

        if (pid2 > 0) {
            // First child exits, orphaning the grandchild (adopted by init).
            // Its copy of the write end closes here; only the grandchild's copy
            // remains, so the parent's read reflects the grandchild's fate.
            _exit(0);
        }

        // Grandchild - build argv and exec

        // Clear AppImage environment before running external tools
        clearAppImageEnvironment();

        QByteArray programBytes = program.toUtf8();
        std::vector<QByteArray> argBytes;
        std::vector<char*> argv;

        argv.push_back(programBytes.data());
        for (const QString& arg : arguments) {
            argBytes.push_back(arg.toUtf8());
            argv.push_back(argBytes.back().data());
        }
        argv.push_back(nullptr);

        // Resolve to absolute path to prevent PATH hijack under elevated privileges.
        QByteArray resolvedProgram = programBytes;
        if (!programBytes.startsWith('/')) {
            static const char *searchDirs[] = {"/usr/bin/", "/bin/", "/usr/sbin/", "/sbin/", nullptr};
            for (const char **dir = searchDirs; *dir; ++dir) {
                QByteArray candidate = QByteArray(*dir) + programBytes;
                if (access(candidate.constData(), X_OK) == 0) {
                    resolvedProgram = candidate;
                    break;
                }
            }
        }
        execv(resolvedProgram.constData(), argv.data());

        // exec failed - report errno to the parent so the status pipe carries a
        // payload instead of closing cleanly (which would read as success).
        const int execErrno = errno;
        ssize_t w;
        do {
            w = write(statusPipe[1], &execErrno, sizeof(execErrno));
        } while (w < 0 && errno == EINTR);
        _exit(127);  // exec failed
    }

    // Parent - close the write end so the grandchild is the only writer, then
    // wait for the first child (which exits as soon as it has forked).
    close(statusPipe[1]);

    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    const bool firstChildOk = (waited == pid) && WIFEXITED(status) && WEXITSTATUS(status) == 0;

    // Read the exec result: EOF (n == 0) means execv() succeeded and closed the
    // write end via FD_CLOEXEC; a payload means it failed and wrote errno.
    bool execOk = false;
    if (firstChildOk) {
        int execErrno = 0;
        ssize_t n;
        do {
            n = read(statusPipe[0], &execErrno, sizeof(execErrno));
        } while (n < 0 && errno == EINTR);

        if (n == 0) {
            execOk = true;  // EOF: exec succeeded
        } else if (n > 0) {
            qWarning() << "launchDetached: exec of" << program
                       << "failed:" << strerror(execErrno);
        } else {
            qWarning() << "launchDetached: status pipe read failed:" << strerror(errno);
        }
    }

    close(statusPipe[0]);
    return execOk;
}

#ifdef QT_DBUS_LIB
// Open an http(s) URL via the xdg-desktop-portal OpenURI interface. Routes
// through the desktop environment's own URL handler, which is more robust than
// xdg-open's MIME lookups and is the only path that works from inside a
// Flatpak/Snap-confined browser environment. Returns true if the portal
// accepted the request.
static bool openUriViaPortal(const QString& uri) {
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        return false;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.portal.Desktop"),
        QStringLiteral("/org/freedesktop/portal/desktop"),
        QStringLiteral("org.freedesktop.portal.OpenURI"),
        QStringLiteral("OpenURI"));
    // OpenURI(parent_window: s, uri: s, options: a{sv}) -> handle: o
    msg << QString() << uri << QVariantMap();

    // Bounded timeout: if the portal is present but unresponsive, fall back to
    // xdg-open rather than blocking the GUI thread for the default 25s.
    QDBusMessage reply = bus.call(msg, QDBus::Block, 2000);
    if (reply.type() == QDBusMessage::ErrorMessage) {
        qWarning() << "OpenURI portal unavailable:" << reply.errorMessage();
        return false;
    }
    qDebug() << "Opened URL via xdg-desktop-portal:" << uri;
    return true;
}
#endif // QT_DBUS_LIB

// Run xdg-open as the original (non-root) user when the GUI is itself elevated,
// so it can reach that user's desktop session. Returns true if a launcher
// process started.
// Whose desktop session a link should be opened on, given that this process
// is running as root.
//
// pkexec and sudo each record the invoking user in the environment, and a
// setuid launch shows as a real uid differing from the effective one. Zero
// means nobody was found: root asked for this directly, and there is no
// other session to hand the link to.
static uid_t resolveOriginalUid(const char* pkexecUid, const char* sudoUid,
                                uid_t realUid, uid_t effectiveUid) {
    if (pkexecUid)
        return static_cast<uid_t>(::atoi(pkexecUid));
    if (sudoUid)
        return static_cast<uid_t>(::atoi(sudoUid));
    if (realUid != effectiveUid)
        return realUid;
    return 0;
}

// Where xdg-open looks for the .desktop files that say which browser to run.
//
// pkexec replaces the environment with "a minimal known and safe" one, and
// XDG_DATA_DIRS is not in it -- so by the time Imager is elevated the value
// is simply gone, and runuser does not put it back either. xdg-open then
// falls back to the specification's default of /usr/local/share:/usr/share.
static QString sessionDataDirs(const QString& userHome, const QProcessEnvironment& env) {
    const QString inherited = env.value(QStringLiteral("XDG_DATA_DIRS"));
    if (!inherited.isEmpty())
        return inherited;

    QStringList candidates;
    if (!userHome.isEmpty())
        candidates << userHome + QStringLiteral("/.local/share/flatpak/exports/share");
    candidates << QStringLiteral("/var/lib/flatpak/exports/share")
               << QStringLiteral("/var/lib/snapd/desktop")
               << QStringLiteral("/usr/local/share")
               << QStringLiteral("/usr/share");

    QStringList present;
    for (const QString& dir : candidates) {
        if (QFileInfo(dir).isDir())
            present << dir;
    }
    return present.join(QLatin1Char(':'));
}

// The arguments for: runuser -u <user> -- env VAR=value ... xdg-open <url>
//
// runuser preserves more of the environment than `pkexec --user` and needs no
// authentication when already root. Only the handful of variables xdg-open
// needs to find the user's session are named; the rest of root's environment
// is not something to hand to a browser. A variable that is not set is left
// out entirely rather than passed as an empty assignment, which would tell
// xdg-open a display exists when it does not.
static QStringList buildOpenUrlAsUserArgs(const QString& username,
                                          const QProcessEnvironment& env,
                                          const QString& url,
                                          const QString& userHome) {
    static const char* const sessionVars[] = {
        "DBUS_SESSION_BUS_ADDRESS",
        "XDG_RUNTIME_DIR",
        "DISPLAY",
        "WAYLAND_DISPLAY",
        "XAUTHORITY",
        // Which xdg-open backend to use -- gio, kde-open, exo-open. Without
        // it xdg-open takes its generic path, which ignores the desktop's own
        // opener. Carried when pkexec happened to leave it.
        "XDG_CURRENT_DESKTOP",
    };

    QStringList envArgs;
    envArgs << QStringLiteral("env");
    for (const char* name : sessionVars) {
        const QString key = QString::fromLatin1(name);
        const QString value = env.value(key);
        if (!value.isEmpty())
            envArgs << QStringLiteral("%1=%2").arg(key, value);
    }

    const QString dataDirs = sessionDataDirs(userHome, env);
    if (!dataDirs.isEmpty())
        envArgs << QStringLiteral("XDG_DATA_DIRS=%1").arg(dataDirs);

    envArgs << QStringLiteral("xdg-open") << url;

    // The -- keeps a username or a URL beginning with a dash from being read
    // as an option to runuser.
    QStringList runuserArgs;
    runuserArgs << QStringLiteral("-u") << username << QStringLiteral("--") << envArgs;
    return runuserArgs;
}

static bool openUrlAsOriginalUser(const QString& url) {
    QString targetUsername;
    QString targetHome;

    const uid_t targetUid = resolveOriginalUid(::getenv("PKEXEC_UID"),
                                               ::getenv("SUDO_UID"),
                                               ::getuid(), ::geteuid());

    if (targetUid != 0) {
        struct passwd* pw = ::getpwuid(targetUid);
        if (pw && pw->pw_name) {
            targetUsername = QString::fromUtf8(pw->pw_name);
            // For the per-user Flatpak export directory. runuser sets HOME
            // for the browser itself; this is only used to name that path.
            if (pw->pw_dir)
                targetHome = QString::fromUtf8(pw->pw_dir);
        }
    }

    if (targetUsername.isEmpty()) {
        qWarning() << "Could not determine original user for xdg-open";
        return false;
    }

    const QStringList runuserArgs = buildOpenUrlAsUserArgs(
        targetUsername, QProcessEnvironment::systemEnvironment(), url, targetHome);

    if (launchDetached(QStringLiteral("runuser"), runuserArgs)) {
        qDebug() << "Started runuser xdg-open";
        return true;
    }

    qWarning() << "Failed to start runuser xdg-open, falling back to pkexec";
    QStringList pkexecArgs;
    pkexecArgs << QStringLiteral("--user") << targetUsername
               << QStringLiteral("xdg-open") << url;
    if (launchDetached(QStringLiteral("pkexec"), pkexecArgs)) {
        qDebug() << "Started pkexec xdg-open";
        return true;
    }

    qWarning() << "Failed to start pkexec xdg-open process";
    return false;
}

bool openUrlExternally(const QUrl& url) {
    const QString urlStr = url.toString();

    // When elevated, xdg-open must run as the original user to reach their
    // desktop session; the portal isn't reachable on root's session bus.
    if (::geteuid() == 0) {
        return openUrlAsOriginalUser(urlStr);
    }

    // Prefer the desktop portal, then fall back to xdg-open.
#ifdef QT_DBUS_LIB
    if (openUriViaPortal(urlStr)) {
        return true;
    }
#endif
    if (launchDetached(QStringLiteral("xdg-open"), QStringList() << urlStr)) {
        qDebug() << "Started xdg-open";
        return true;
    }
    qWarning() << "Failed to start xdg-open process";
    return false;
}

// The command line pkexec is given to re-run this application as root.
//
// Pure, and exposed through TestAPI, because what ends up here is what runs
// with root's authority. Two things in particular: the program is the
// resolved bundle path rather than argv[0], which a caller controls and
// which the installed policy would otherwise be lent to; and the user's own
// arguments are forwarded one element each, never joined into a string for
// something else to split again.
//
// --disable-internal-agent stops pkexec spawning its own text-mode polkit
// agent, which fights the desktop's and produces duplicate prompts or hangs.
static QStringList buildElevationCommand(const QString& bundlePath,
                                         const QStringList& userArgs) {
    QStringList command;
    command << QStringLiteral("/usr/bin/pkexec")
            << QStringLiteral("--disable-internal-agent")
            << bundlePath;
    command += userArgs;
    return command;
}

bool tryElevate(int argc, char** argv) {
    // Only attempt elevation if not already root, have a bundle path, and have a polkit policy
    const char* bundlePath = getBundlePath();
    if (!bundlePath || ::geteuid() == 0) {
        return false;
    }

    if (access("/usr/bin/pkexec", X_OK) != 0 || !hasPolkitPolicyForPath(bundlePath)) {
        return false;
    }

    QStringList forwarded;
    for (int i = 1; i < argc; i++)
        forwarded << QString::fromLocal8Bit(argv[i]);

    const QStringList elevated = buildElevationCommand(
        QString::fromUtf8(bundlePath), forwarded);

    const int newArgc = elevated.size();
    char** newArgv = new char*[newArgc + 1];
    QList<QByteArray> held;
    held.reserve(newArgc);
    for (int i = 0; i < newArgc; i++) {
        held << elevated[i].toLocal8Bit();
        newArgv[i] = strdup(held[i].constData());
    }
    newArgv[newArgc] = nullptr;
    
    pid_t pid = fork();
    
    if (pid < 0) {
        for (int i = 0; i < newArgc; i++) free(newArgv[i]);
        delete[] newArgv;
        return false;
    }
    
    if (pid == 0) {
        execv("/usr/bin/pkexec", newArgv);
        _exit(127);
    }
    
    int status;
    waitpid(pid, &status, 0);
    
    for (int i = 0; i < newArgc; i++) free(newArgv[i]);
    delete[] newArgv;
    
    if (WIFEXITED(status)) {
        int exitCode = WEXITSTATUS(status);
        if (exitCode == 0) {
            _exit(0);  // Elevated process completed successfully
        } else if (exitCode == 126 || exitCode == 127) {
            return false;  // User cancelled or auth failed
        } else {
            _exit(exitCode);
        }
    } else if (WIFSIGNALED(status)) {
        _exit(128 + WTERMSIG(status));
    }
    
    return false;
}

bool runElevatedPolicyInstaller() {
    const char* bundlePath = getBundlePath();
    if (!bundlePath) {
        return false;
    }
    
    // Use pkexec to run ourselves with --install-elevation-policy
    QStringList args;
    args << "--disable-internal-agent";
    args << QString::fromUtf8(bundlePath);
    args << "--install-elevation-policy";
    
    QProcess process;
    process.start("/usr/bin/pkexec", args);
    
    if (!process.waitForStarted(5000) || !process.waitForFinished(60000)) {
        process.kill();
        return false;
    }
    
    return process.exitCode() == 0;
}

void execElevated(const QStringList& extraArgs) {
    const char* bundlePath = getBundlePath();
    if (!bundlePath) {
        return;
    }
    
    // Build argument list for exec
    std::vector<std::string> argStrings;
    argStrings.push_back("pkexec");
    argStrings.push_back("--disable-internal-agent");
    argStrings.push_back(bundlePath);
    
    for (const QString& arg : extraArgs) {
        argStrings.push_back(arg.toStdString());
    }
    
    std::vector<char*> argv;
    for (auto& s : argStrings) {
        argv.push_back(const_cast<char*>(s.c_str()));
    }
    argv.push_back(nullptr);
    
    fflush(stdout);
    fflush(stderr);
    execv("/usr/bin/pkexec", argv.data());
    
    // Only reached if exec failed
    qWarning() << "Failed to exec pkexec:" << strerror(errno);
}

bool isScrollInverted(bool qtInvertedFlag) {
    // On Linux, Qt's inverted flag behavior varies by desktop environment.
    // Most modern DEs (GNOME, KDE) correctly report it, so we pass through.
    return qtInvertedFlag;
}

bool prefersReducedMotion() {
    // Use absolute paths for external commands — this function may run in an
    // elevated (root) context after pkexec.  Relative names would search PATH,
    // which could be user-controlled.

    // GNOME: org.gnome.desktop.interface enable-animations
    // This is the standard accessibility setting on GNOME-based desktops.
    {
        const QString bin = QStringLiteral("/usr/bin/gsettings");
        if (QFileInfo::exists(bin)) {
            QProcess gsettings;
            gsettings.start(bin, {"get", "org.gnome.desktop.interface", "enable-animations"});
            if (gsettings.waitForFinished(500)) {
                QString value = gsettings.readAllStandardOutput().trimmed();
                if (value == "false") {
                    return true;
                }
            }
        }
    }

    // KDE Plasma 5.67+: AnimationDurationFactor=0 disables animations
    // Prefer kreadconfig6 (Plasma 6), fallback to kreadconfig5 (Plasma 5).
    {
        QString bin = QStringLiteral("/usr/bin/kreadconfig6");
        if(!QFileInfo::exists(bin)) {
            bin = QStringLiteral("/usr/bin/kreadconfig5");
        }
        if (QFileInfo::exists(bin)) {
            QProcess kreadconfig;
            kreadconfig.start(bin, {"--group", "KDE", "--key", "AnimationDurationFactor"});
            if (kreadconfig.waitForFinished(500)) {
                QString value = kreadconfig.readAllStandardOutput().trimmed();
                bool ok = false;
                double factor = value.toDouble(&ok);
                if (ok && factor == 0.0) {
                    return true;
                }
            }
        }
    }

    // Fallback: GTK3 settings file — works on Raspberry Pi OS, XFCE, MATE,
    // LXDE, LXQt, and any other GTK-based desktop without GSettings.
    // Users can set gtk-enable-animations=0 in ~/.config/gtk-3.0/settings.ini
    {
        QString gtkSettingsPath = QDir::homePath() + "/.config/gtk-3.0/settings.ini";
        QFile gtkSettings(gtkSettingsPath);
        if (gtkSettings.open(QIODevice::ReadOnly | QIODevice::Text)) {
            while (!gtkSettings.atEnd()) {
                const QString line = gtkSettings.readLine().trimmed();
                const int eq = line.indexOf('=');
                if (eq < 0)
                    continue;   // section header, comment, or a malformed line
                // Compared whole rather than by prefix. startsWith() also
                // matched any longer key beginning the same way, and the stop
                // below then ended the search -- so such a line placed above
                // the real one made a user who had asked for reduced motion
                // read as not having asked.
                if (line.left(eq).trimmed() != QLatin1String("gtk-enable-animations"))
                    continue;
                const QString value = line.mid(eq + 1).trimmed();
                if (value == "0" || value == "false") {
                    return true;
                }
                break;   // the key is set and says animations are wanted
            }
        }
    }

    return false;
}

// On PATH, which is where every distribution and macOS put it.
QString sshKeyGenPath() {
    return QStringLiteral("ssh-keygen");
}

QString getWriteDevicePath(const QString& devicePath) {
    // Linux uses the same device path for both buffered and direct I/O.
    // Direct I/O is controlled via O_DIRECT flag, not device path.
    return devicePath;
}

QString getEjectDevicePath(const QString& devicePath) {
    // No path transformation needed on Linux.
    return devicePath;
}

// Whether a /proc/mounts entry belongs to `devicePath` -- either the whole
// disk or one of its partitions. Pure, and exposed through TestAPI, because
// getting it wrong means unmounting a filesystem on some other device.
static bool mountIsOnDevice(const char* devicePath, const char* mountSource) {
    if (!devicePath || !mountSource)
        return false;

    const size_t deviceLen = strlen(devicePath);
    if (deviceLen == 0)
        return false;
    if (strncmp(mountSource, devicePath, deviceLen) != 0)
        return false;

    const char* suffix = mountSource + deviceLen;
    if (*suffix == '\0')
        return true;                    // the whole disk is mounted

    if (devicePath[deviceLen - 1] >= '0' && devicePath[deviceLen - 1] <= '9') {
        if (*suffix != 'p')
            return false;
        ++suffix;
    }

    // Whatever remains has to be the partition number and nothing else, so
    // that sda_backup, mmcblk0boot0 and loop11 are all left alone.
    if (*suffix == '\0')
        return false;
    for (const char* c = suffix; *c != '\0'; ++c)
        if (*c < '0' || *c > '9')
            return false;
    return true;
}

DiskResult unmountDisk(const QString& device) {
    QByteArray deviceBytes = device.toUtf8();
    const char* devicePath = deviceBytes.constData();
    
    // Verify device exists and is not a directory
    struct stat stats;
    if (stat(devicePath, &stats) != 0) {
        int savedErrno = errno;
        qWarning() << "unmountDisk: stat failed for" << device << "-" << strerror(savedErrno);
        return DiskResult::InvalidDrive;
    }
    if (S_ISDIR(stats.st_mode)) {
        qWarning() << "unmountDisk: path is a directory, not a device:" << device;
        return DiskResult::InvalidDrive;
    }
    
    // Find all mount points for this device and its partitions
    std::vector<std::string> mountDirs;
    
    FILE* procMounts = setmntent("/proc/mounts", "r");
    if (!procMounts) {
        int savedErrno = errno;
        qWarning() << "unmountDisk: couldn't read /proc/mounts -" << strerror(savedErrno);
        return DiskResult::Error;
    }
    
    struct mntent* mnt;
    struct mntent data;
    char mntBuf[4096 + 1024];  // Buffer for getmntent_r
    
    while ((mnt = getmntent_r(procMounts, &data, mntBuf, sizeof(mntBuf)))) {
        if (mountIsOnDevice(devicePath, mnt->mnt_fsname)) {
            qDebug() << "unmountDisk: found mount" << mnt->mnt_dir << "for" << mnt->mnt_fsname;
            mountDirs.push_back(mnt->mnt_dir);
        }
    }
    endmntent(procMounts);
    
    if (mountDirs.empty()) {
        qDebug() << "unmountDisk: no mounts found for" << device;
        return DiskResult::Success;  // Nothing to unmount
    }
    
    // Unmount each mount point
    // Strategy:
    // 1. Try normal unmount first (no flags) - cleanest, ensures all data flushed
    // 2. MNT_EXPIRE (mark for expiry, second call unmounts if idle)
    // 3. MNT_DETACH (lazy unmount) - WARNING: can leave fs in inconsistent state
    //    if there are open files, use only after user has been warned
    // 4. MNT_FORCE - for truly stuck filesystems (usually network mounts)
    //
    // Note: We prefer MNT_DETACH over MNT_FORCE because MNT_FORCE can corrupt
    // data on some filesystem types, while MNT_DETACH is safer (waits for
    // open files to close before actual unmount).
    
    size_t unmountCount = 0;
    std::vector<std::string> failedMounts;
    
    for (const std::string& mountDir : mountDirs) {
        const char* mountPath = mountDir.c_str();
        bool unmounted = false;
        
        // First attempt: normal unmount (cleanest, waits for all I/O)
        if (umount(mountPath) == 0) {
            qDebug() << "unmountDisk: unmounted" << mountPath << "(normal)";
            unmounted = true;
        }
        // Second attempt: MNT_EXPIRE (mark for expiry)
        else if (umount2(mountPath, MNT_EXPIRE) == 0) {
            qDebug() << "unmountDisk: unmounted" << mountPath << "(MNT_EXPIRE first call)";
            unmounted = true;
        }
        // Third attempt: MNT_EXPIRE again (actually unmounts if still idle)
        else if (umount2(mountPath, MNT_EXPIRE) == 0) {
            qDebug() << "unmountDisk: unmounted" << mountPath << "(MNT_EXPIRE second call)";
            unmounted = true;
        }
        // Fourth attempt: MNT_DETACH (lazy unmount)
        // This makes the mount point unavailable immediately but actual unmount
        // happens when all open file handles are closed. Safe for our use case
        // since we're about to overwrite the device anyway.
        else if (umount2(mountPath, MNT_DETACH) == 0) {
            qDebug() << "unmountDisk: unmounted" << mountPath << "(MNT_DETACH/lazy)";
            unmounted = true;
        }
        // Last resort: MNT_FORCE (can cause data loss on some filesystems!)
        else if (umount2(mountPath, MNT_FORCE) == 0) {
            qWarning() << "unmountDisk: force-unmounted" << mountPath << "(MNT_FORCE - may cause data loss)";
            unmounted = true;
        }
        
        if (unmounted) {
            unmountCount++;
        } else {
            int savedErrno = errno;
            qWarning() << "unmountDisk: failed to unmount" << mountPath << ":" << strerror(savedErrno);
            failedMounts.push_back(mountDir);
        }
    }
    
    if (unmountCount == mountDirs.size()) {
        return DiskResult::Success;
    } else if (unmountCount == 0) {
        // All mounts failed - likely a permissions or busy issue
        qWarning() << "unmountDisk: all" << mountDirs.size() << "mounts failed for" << device;
        return DiskResult::Busy;
    } else {
        // Partial success - some mounts succeeded, some failed
        // This is still a failure but we should log what succeeded for debugging
        qWarning() << "unmountDisk: partial failure -" << unmountCount << "of" 
                   << mountDirs.size() << "mounts succeeded for" << device;
        qWarning() << "unmountDisk: failed mounts:" << failedMounts.size();
        for (const auto& failed : failedMounts) {
            qWarning() << "  -" << QString::fromStdString(failed);
        }
        return DiskResult::Busy;
    }
}

DiskResult ejectDisk(const QString& device) {
    // On Linux, ejecting is essentially the same as unmounting.
    // The kernel handles making the device safe to remove.
    // For true hardware eject (e.g., CD drives), we would use CDROMEJECT ioctl,
    // but for SD cards and USB drives, unmounting is sufficient.
    return unmountDisk(device);
}

DiskResult refreshDiskView(const QString& device) {
    // The kernel re-reads the partition table when the exclusive device handle
    // is closed (BLKRRPART is also available, but unnecessary in the normal
    // flow), and udev handles drive-name reassignment without our help.
    Q_UNUSED(device);
    return DiskResult::Success;
}

const char* findCACertBundle()
{
    // Common CA certificate bundle paths across Linux distributions.
    // AppImages and other portable distributions bundle libcurl with a
    // hardcoded CA certificate path from the build system. When run on a
    // different distribution, this path may not exist, causing SSL/TLS
    // connections to fail.
    //
    // Order matters: more common/modern paths first for faster lookup.
    static const char* caPaths[] = {
        "/etc/ssl/certs/ca-certificates.crt",                    // Debian, Ubuntu, Arch, Gentoo
        "/etc/pki/tls/certs/ca-bundle.crt",                      // Fedora, RHEL, CentOS
        "/etc/ssl/ca-bundle.pem",                                // OpenSUSE
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",     // CentOS/RHEL 7+
        "/etc/ssl/cert.pem",                                     // Alpine
        "/etc/pki/tls/cacert.pem",                               // OpenELEC
        "/etc/ca-certificates/extracted/tls-ca-bundle.pem",      // Arch with ca-certificates-utils
        "/usr/local/share/certs/ca-root-nss.crt",                // FreeBSD
        "/usr/share/ssl/certs/ca-bundle.crt",                    // Older RHEL
        nullptr
    };

    // Looked up once, though every curl handle setup asks, from whichever
    // thread owns the handle. A function-local static is initialised exactly
    // once however many threads arrive together; the flag-and-pointer pair it
    // replaces could be seen set before the path it guarded, handing curl a
    // null bundle.
    static const char* const cachedPath = []() -> const char* {
        for (int i = 0; caPaths[i] != nullptr; i++)
        {
            if (access(caPaths[i], R_OK) == 0)
                return caPaths[i];
        }
        return nullptr;  // curl will use its compiled-in default
    }();
    return cachedPath;
}

void clearAppImageEnvironment() {
    // AppImages set LD_LIBRARY_PATH and LD_PRELOAD to use bundled libraries.
    // External tools need system libraries instead, otherwise they may fail
    // due to symbol conflicts (e.g., PAM modules failing with "cannot open
    // session: Module is unknown", or KDE tools failing with Qt version
    // mismatches like "version `Qt_6.10' not found").
    //
    // This is safe because forked children running external tools don't need
    // our bundled libraries.
    unsetenv("LD_LIBRARY_PATH");
    unsetenv("LD_PRELOAD");
}

bool registerUriScheme() {
    // $APPIMAGE (set by the AppImage runtime) or the resolved /proc/self/exe.
    // %u makes the OS pass the rpi-imager:// callback URL as an argument.
    const char* bundle = getBundlePath();
    if (!bundle || bundle[0] == '\0') {
        qWarning() << "registerUriScheme: could not resolve executable path";
        return false;
    }
    const QString execPath = QString::fromUtf8(bundle);

    // NoDisplay keeps this out of the application menu — it exists purely as a
    // scheme handler, not a second launcher entry alongside the packaged one.
    const QString desktopContents = QStringLiteral(
        "[Desktop Entry]\n"
        "Type=Application\n"
        "Name=Raspberry Pi Imager\n"
        "Exec=%1 %u\n"
        "Icon=rpi-imager\n"
        "Terminal=false\n"
        "NoDisplay=true\n"
        "MimeType=x-scheme-handler/rpi-imager;\n").arg(execPath);
    const QByteArray desktopBytes = desktopContents.toUtf8();

    const QString appsDir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
                            + QStringLiteral("/applications");
    const QString desktopName = QStringLiteral("com.raspberrypi.rpi-imager-uri-handler.desktop");
    const QString desktopPath = appsDir + QLatin1Char('/') + desktopName;
    PlatformQuirks::InvokingUserFsScope asUser;

    // Idempotent: if the entry already matches, assume registration is current
    // and skip the desktop-database tools so steady-state startup stays cheap.
    {
        QFile existing(desktopPath);
        if (existing.open(QIODevice::ReadOnly) && existing.readAll() == desktopBytes) {
            return true;
        }
    }

    if (!QDir().mkpath(appsDir)) {
        qWarning() << "registerUriScheme: cannot create" << appsDir;
        return false;
    }

    // Atomic write so a crash mid-write can't leave a truncated handler entry.
    QSaveFile file(desktopPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qWarning() << "registerUriScheme: cannot write" << desktopPath
                   << file.errorString();
        return false;
    }
    file.write(desktopBytes);
    if (!file.commit()) {
        qWarning() << "registerUriScheme: commit failed for" << desktopPath;
        return false;
    }

    // Refresh the desktop database and set ourselves as the default handler.
    // Best-effort with bounded waits: a missing tool just means we rely on the
    // MimeType association. Clear the AppImage library overrides for the child
    // so these system tools load their own libraries (see clearAppImageEnvironment).
    auto runTool = [](QString prog, QStringList args) {
        runAsInvokingUser(prog, args);
        QProcess p;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove(QStringLiteral("LD_LIBRARY_PATH"));
        env.remove(QStringLiteral("LD_PRELOAD"));
        p.setProcessEnvironment(env);
        p.start(prog, args);
        if (!p.waitForStarted(2000)) {
            return;  // tool not present on this system
        }
        p.waitForFinished(3000);
    };
    runTool(QStringLiteral("update-desktop-database"), QStringList() << appsDir);
    runTool(QStringLiteral("xdg-mime"),
            QStringList() << QStringLiteral("default") << desktopName
                          << QStringLiteral("x-scheme-handler/rpi-imager"));

    qDebug() << "Registered rpi-imager:// scheme handler at" << desktopPath;
    return true;
}

qreal detectTextScaleFactor()
{
    // If QT_SCALE_FACTOR is already set (embedded mode sets it from the display
    // DPI/resolution in applyEmbeddedDisplayScaling), don't add text scaling on
    // top — the whole UI is already scaled uniformly by Qt.
    if (!qgetenv("QT_SCALE_FACTOR").isEmpty()) {
        return 1.0;
    }

    // Strategy 1: GSettings text-scaling-factor (GNOME/GTK accessibility scaling)
    {
        QProcess gsettings;
        gsettings.start("gsettings", {"get", "org.gnome.desktop.interface", "text-scaling-factor"});
        if (gsettings.waitForFinished(500)) {
            bool ok = false;
            qreal factor = gsettings.readAllStandardOutput().trimmed().toDouble(&ok);
            if (ok && factor >= 0.5 && factor <= 3.0 && qAbs(factor - 1.0) > 0.05) {
                qDebug() << "Text scale factor from GSettings text-scaling-factor:" << factor;
                return factor;
            }
        }
    }

    // Strategy 2: GSettings font-name — parse size from "FontFamily Size" format
    // e.g., "PibotoLt 14" → 14pt. Compare to 10pt baseline.
    {
        QProcess gsettings;
        gsettings.start("gsettings", {"get", "org.gnome.desktop.interface", "font-name"});
        if (gsettings.waitForFinished(500)) {
            QString output = gsettings.readAllStandardOutput().trimmed();
            // GSettings returns values in single quotes: 'PibotoLt 14'
            output.remove('\'');
            // The font size is the last whitespace-delimited token
            int lastSpace = output.lastIndexOf(' ');
            if (lastSpace > 0) {
                bool ok = false;
                qreal fontSize = output.mid(lastSpace + 1).toDouble(&ok);
                if (ok && fontSize > 0) {
                    const qreal baseline = 10.0;
                    qreal factor = fontSize / baseline;
                    if (factor >= 0.5 && factor <= 3.0 && qAbs(factor - 1.0) > 0.05) {
                        qDebug() << "Text scale factor from GSettings font-name:" << factor
                                 << "(font:" << output << ")";
                        return factor;
                    }
                }
            }
        }
    }

    // Strategy 3: GDK_DPI_SCALE environment variable
    {
        QByteArray gdkDpiScale = qgetenv("GDK_DPI_SCALE");
        if (!gdkDpiScale.isEmpty()) {
            bool ok = false;
            qreal factor = gdkDpiScale.toDouble(&ok);
            if (ok && factor >= 0.5 && factor <= 3.0) {
                qDebug() << "Text scale factor from GDK_DPI_SCALE:" << factor;
                return factor;
            }
        }
    }

    return 1.0;
}

qreal fontDpiCorrection()
{
    return 72.0 / 96.0;
}

void logFontEngine()
{
    qDebug() << "Font engine: freetype (fontconfig)";
}

namespace {

// Connected display, as read from /sys/class/drm. Physical dimensions are
// optional (0 = unknown) because many panels report no usable size.
struct DrmDisplay {
    int widthPx = 0;
    int heightPx = 0;
    int widthMm = 0;
    int heightMm = 0;
    bool valid() const { return widthPx > 0 && heightPx > 0; }
};

// The composition the embedded layout is drawn for. The embedded UI is a fixed
// composition rather than a reflowing one -- the sidebar is 200 logical px, the
// content column is capped at Style.sectionMaxWidth, the buttons are 40 tall --
// so handed more logical pixels it does not grow into them, it draws the same
// small composition in the middle of a large screen. The scale factor is
// therefore chosen to hand it a canvas the size of the composition itself.
//
// The width is main.qml's desktop window width. The height is not: the window
// is 450, but the customisation steps expand the sidebar to eleven entries plus
// a footer, and 480 rows demonstrably clips "Done" off the bottom while 540
// fits it with headroom (see src/test/embedded_scaling, which renders those
// steps). 540 also happens to give every 16:9 mode a 960x540 canvas that
// divides the panel exactly.
constexpr int kDesignWidthPx = 680;
constexpr int kDesignHeightPx = 540;

// A panel already within an eighth of the design canvas is left at 1.0. On the
// smallest screens a fractional ratio is where it shows most, and the few
// unused pixels cost less than scaling an 800x480 panel by 1.07.
constexpr qreal kSnapToOneBelow = 1.125;

// Below this the UI would be drawn smaller than the canvas it was designed
// for, which clips rather than shrinks; above it, a mode is far likelier to be
// a misreported EDID than a real panel (6.0 still gives 8K a 1280x720 canvas).
constexpr qreal kMinScale = 1.0;
constexpr qreal kMaxScale = 6.0;

// How far below the fitted ratio the search for an exactly-tiling factor is
// allowed to look, and enough slack to keep a ratio like 2160/4.8 -- which
// lands a whisker above 450 in binary floating point -- from being read as 451
// logical rows and missing the exact fit entirely.
constexpr qreal kTilingSearchSlack = 1.05;
constexpr qreal kFpSlack = 1e-6;

// Largest mode dimension treated as real. DRM's own limit is well inside this,
// so anything larger is a misreported EDID rather than a panel.
constexpr int kMaxModeDimension = 32768;

// Derive the physical image size (mm) from a raw EDID block. Prefers the
// per-millimetre size in the first detailed timing descriptor; falls back to
// the coarse centimetre-granularity bytes in the basic display parameters.
// Returns {0, 0} when neither is usable.
QSize physicalSizeFromEdid(const QByteArray &edid)
{
    if (edid.size() < 128)
        return {};
    const auto *b = reinterpret_cast<const unsigned char *>(edid.constData());

    // Validate the fixed EDID header before trusting any offsets.
    static const unsigned char kHeader[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    if (std::memcmp(b, kHeader, sizeof(kHeader)) != 0)
        return {};

    // First detailed timing descriptor lives at offset 54. It carries the
    // image size in mm, but only when it is an actual timing descriptor
    // (non-zero pixel clock) rather than a monitor descriptor.
    constexpr int kDtd = 54;
    if (b[kDtd] != 0 || b[kDtd + 1] != 0) {
        const int hMm = b[kDtd + 12] | ((b[kDtd + 14] & 0xF0) << 4);
        const int vMm = b[kDtd + 13] | ((b[kDtd + 14] & 0x0F) << 8);
        if (hMm > 0 && vMm > 0)
            return QSize(hMm, vMm);
    }

    // Basic display parameters: max image size in cm (bytes 0x15 / 0x16).
    const int hCm = b[21];
    const int vCm = b[22];
    if (hCm > 0 && vCm > 0)
        return QSize(hCm * 10, vCm * 10);

    return {};
}

// Find the first connected DRM connector that advertises a usable mode, and
// read its native resolution plus best-effort physical size.
DrmDisplay readConnectedDisplay()
{
    DrmDisplay info;
    const QDir drmDir(QStringLiteral("/sys/class/drm"));
    const QStringList connectors = drmDir.entryList(
        QStringList() << QStringLiteral("card*-*"),
        QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);

    for (const QString &connector : connectors) {
        const QString base = drmDir.absoluteFilePath(connector);

        // Skip outputs that aren't connected.
        QFile statusFile(base + QStringLiteral("/status"));
        if (!statusFile.open(QIODevice::ReadOnly))
            continue;
        if (statusFile.readAll().trimmed() != QByteArray("connected"))
            continue;

        // Native resolution = first (preferred) line of the modes file.
        int w = 0, h = 0;
        QFile modesFile(base + QStringLiteral("/modes"));
        if (modesFile.open(QIODevice::ReadOnly)) {
            const QByteArray firstMode = modesFile.readLine().trimmed();
            const int xPos = firstMode.indexOf('x');
            if (xPos > 0) {
                w = firstMode.left(xPos).toInt();
                h = firstMode.mid(xPos + 1).toInt();
            }
        }
        // A dimension beyond kMaxModeDimension is not a panel the kernel could
        // have driven, and the scaling arithmetic downstream derives loop
        // bounds from these numbers, so refuse rather than carry them.
        if (w <= 0 || h <= 0 || w > kMaxModeDimension || h > kMaxModeDimension)
            continue;  // connected but advertises no usable mode

        info.widthPx = w;
        info.heightPx = h;

        // Physical size from EDID (frequently absent on DSI panels).
        QFile edidFile(base + QStringLiteral("/edid"));
        if (edidFile.open(QIODevice::ReadOnly)) {
            const QSize mm = physicalSizeFromEdid(edidFile.readAll());
            info.widthMm = mm.width();
            info.heightMm = mm.height();
        }

        qInfo() << "Embedded scaling: connector" << connector
                << QStringLiteral("%1x%2 px").arg(w).arg(h)
                << (info.widthMm > 0
                        ? QStringLiteral("%1x%2 mm").arg(info.widthMm).arg(info.heightMm)
                        : QStringLiteral("(no physical size)"));
        break;
    }
    return info;
}

} // namespace

void applyEmbeddedDisplayScaling()
{
    // A manually-set QT_SCALE_FACTOR (environment override, testing, or a site
    // policy) always wins — never clobber it.
    if (!qgetenv("QT_SCALE_FACTOR").isEmpty()) {
        qInfo() << "Embedded scaling: QT_SCALE_FACTOR already set to"
                << qgetenv("QT_SCALE_FACTOR") << "- leaving untouched";
        return;
    }

    const DrmDisplay display = readConnectedDisplay();
    if (!display.valid()) {
        qWarning() << "Embedded scaling: no connected display found via DRM;"
                   << "leaving QT_SCALE_FACTOR unset (Qt defaults to 1.0)";
        return;
    }

    // Fit the design canvas to the panel, letting whichever axis runs out
    // first decide. On a 16:9 panel that is the height, which is why every
    // 16:9 resolution ends up with the same 800x450-ish canvas and therefore
    // the same composition, however many pixels the panel actually has.
    const qreal fit = qMin(static_cast<qreal>(display.widthPx) / kDesignWidthPx,
                           static_cast<qreal>(display.heightPx) / kDesignHeightPx);

    qreal scale = fit < kSnapToOneBelow ? 1.0 : fit;
    scale = qBound(kMinScale, scale, kMaxScale);

    // Snap to a factor that divides the panel exactly in both axes, so the
    // window covers the framebuffer with nothing left over. Under linuxfb the
    // window *is* the framebuffer, with no compositor to absorb a rounding
    // error: a factor of 4.75 on a 4K panel leaves it 2 px short across and 1 px
    // over down, which shows as an unpainted seam along the edge.
    //
    // Scanning upward from the smallest usable logical height, the first height
    // whose matching width is also whole wins. On every common mode that is the
    // fitted ratio itself -- 2160 / 4.8 is exactly 450 rows. The search gives up
    // after a few per cent because on an awkward mode such as 1366x768 the next
    // exactly-tiling factor is 1.0, a third of the way down, and a 1 px seam
    // costs far less than a third of the UI's size.
    const qint64 minRows = static_cast<qint64>(std::ceil(display.heightPx / scale - kFpSlack));
    const qint64 maxRows = static_cast<qint64>(minRows * kTilingSearchSlack);
    for (qint64 rows = minRows; rows <= maxRows; ++rows) {
        if ((static_cast<qint64>(display.widthPx) * rows) % display.heightPx == 0) {
            scale = static_cast<qreal>(display.heightPx) / static_cast<qreal>(rows);
            break;
        }
    }

    // Density deliberately plays no part in the choice. Viewing distance grows
    // with panel size, so keeping the composition proportional to the panel
    // holds its apparent size roughly constant, whereas scaling to a fixed
    // physical size leaves the UI marooned in the corner of anything large.
    // The panel's reported size is still logged: it is the first thing anyone
    // wants when diagnosing a display in the field.
    if (display.widthMm > 0) {
        const qreal dpi = display.widthPx * 25.4 / display.widthMm;
        qInfo().nospace() << "Embedded scaling: panel reports " << display.widthMm << "x"
                          << display.heightMm << " mm (" << qRound(dpi)
                          << " DPI) — logged for diagnostics, not used for scaling";
    }

    const qreal logicalWidth = display.widthPx / scale;
    const qreal logicalHeight = display.heightPx / scale;
    const bool tiles = qAbs(logicalWidth - qRound(logicalWidth)) < 0.01
                    && qAbs(logicalHeight - qRound(logicalHeight)) < 0.01;

    qputenv("QT_SCALE_FACTOR", QByteArray::number(scale));
    qInfo().nospace() << "Embedded scaling: " << display.widthPx << "x" << display.heightPx
                      << " panel fits the " << kDesignWidthPx << "x" << kDesignHeightPx
                      << " design canvas " << QString::number(fit, 'f', 2).toUtf8().constData()
                      << " times over -> QT_SCALE_FACTOR=" << scale
                      << " (logical canvas " << qRound(logicalWidth) << "x" << qRound(logicalHeight)
                      << (tiles ? ", tiles exactly)" : ", does not tile exactly)");
}

} // namespace PlatformQuirks

namespace PlatformQuirks {

bool canReadFile(const QString &path)
{
    return QFileInfo(path).isReadable();
}

bool isUsbDeviceWithoutDriver(quint16, quint16)
{
    return false;
}

} // namespace PlatformQuirks
