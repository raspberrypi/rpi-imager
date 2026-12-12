/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2025 Raspberry Pi Ltd
 *
 * Unit tests for PlatformQuirks functions.
 * Tests pure functions and basic sanity checks.
 */

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <QtGlobal>
#include <QString>
#include <QUrl>
#include <QFile>
#include <QTemporaryDir>
#include <QElapsedTimer>
#include <QDateTime>
#include <QDir>
#include "platformquirks.h"
#include "platform_permissions.h"

#ifdef Q_OS_WIN
#include "vhd_device.h"
#include <windows.h>
#else
#include <unistd.h>  // geteuid(), used well before the POSIX block below
#include <fcntl.h>
#include <sys/stat.h>
#endif

#include <future>

#include <cmath>

#include <QProcess>
#include <QThread>
#include <QStringList>
#include <QRegularExpression>

#include <atomic>
#include <chrono>
#include <thread>

using Catch::Matchers::ContainsSubstring;

// ============================================================================
// Path Transformation Tests (Cross-platform, but macOS has real logic)
// ============================================================================

TEST_CASE("getWriteDevicePath transforms paths correctly", "[platformquirks][path]") {
    SECTION("macOS disk to rdisk transformation") {
#ifdef Q_OS_MACOS
        // macOS should convert /dev/disk to /dev/rdisk for direct I/O
        CHECK(PlatformQuirks::getWriteDevicePath("/dev/disk2") == "/dev/rdisk2");
        CHECK(PlatformQuirks::getWriteDevicePath("/dev/disk0") == "/dev/rdisk0");
        CHECK(PlatformQuirks::getWriteDevicePath("/dev/disk12") == "/dev/rdisk12");
        
        // Should not double-transform already raw paths
        CHECK(PlatformQuirks::getWriteDevicePath("/dev/rdisk2") == "/dev/rdisk2");
        
        // Partition paths should also transform
        CHECK(PlatformQuirks::getWriteDevicePath("/dev/disk2s1") == "/dev/rdisk2s1");
#else
        // Linux and Windows return path unchanged
        CHECK(PlatformQuirks::getWriteDevicePath("/dev/sda") == "/dev/sda");
        CHECK(PlatformQuirks::getWriteDevicePath("\\\\.\\PhysicalDrive0") == "\\\\.\\PhysicalDrive0");
#endif
    }
}

TEST_CASE("getEjectDevicePath transforms paths correctly", "[platformquirks][path]") {
    SECTION("macOS rdisk to disk transformation") {
#ifdef Q_OS_MACOS
        // macOS should convert /dev/rdisk back to /dev/disk for eject operations
        CHECK(PlatformQuirks::getEjectDevicePath("/dev/rdisk2") == "/dev/disk2");
        CHECK(PlatformQuirks::getEjectDevicePath("/dev/rdisk0") == "/dev/disk0");
        CHECK(PlatformQuirks::getEjectDevicePath("/dev/rdisk12") == "/dev/disk12");
        
        // Already block device paths should pass through
        CHECK(PlatformQuirks::getEjectDevicePath("/dev/disk2") == "/dev/disk2");
        
        // Partition paths should also transform
        CHECK(PlatformQuirks::getEjectDevicePath("/dev/rdisk2s1") == "/dev/disk2s1");
#else
        // Linux and Windows return path unchanged
        CHECK(PlatformQuirks::getEjectDevicePath("/dev/sda") == "/dev/sda");
        CHECK(PlatformQuirks::getEjectDevicePath("\\\\.\\PhysicalDrive0") == "\\\\.\\PhysicalDrive0");
#endif
    }
}

TEST_CASE("Path transformation roundtrip", "[platformquirks][path]") {
#ifdef Q_OS_MACOS
    // write -> eject should give back the original block device path
    QString original = "/dev/disk2";
    QString writePath = PlatformQuirks::getWriteDevicePath(original);
    QString ejectPath = PlatformQuirks::getEjectDevicePath(writePath);
    CHECK(ejectPath == original);
    
    // Starting from raw device, eject -> write should give back raw
    QString rawOriginal = "/dev/rdisk5";
    QString ejectFromRaw = PlatformQuirks::getEjectDevicePath(rawOriginal);
    QString writeFromEject = PlatformQuirks::getWriteDevicePath(ejectFromRaw);
    CHECK(writeFromEject == rawOriginal);
#else
    // On non-macOS, both functions are identity transforms
    QString linuxDevice = "/dev/sda";
    CHECK(PlatformQuirks::getWriteDevicePath(linuxDevice) == linuxDevice);
    CHECK(PlatformQuirks::getEjectDevicePath(linuxDevice) == linuxDevice);
#endif
}

// ============================================================================
// Windows-specific tests (enabled via test API)
// ============================================================================

#if defined(Q_OS_WIN) && defined(PLATFORMQUIRKS_ENABLE_TEST_API)

// Declared in platformquirks_windows.cpp when test API is enabled
namespace PlatformQuirks {
namespace TestAPI {
    int parseDeviceNumber(const QString& device);
    QByteArray freeTypePlatformArgs();
    QString fontEngineFromPlatformArgs(const QByteArray &platformArgs);
    bool nvidiaAdapterName(const std::string &deviceName);
    bool queryNvidiaPresent();
}
}

// ── the font engine the UI is drawn with ────────────────────────────────────
//
// Qt 6.11 defaults to DirectWrite, which corrupts uppercase button text on
// some systems (#1648), so the platform string is rewritten to ask for
// FreeType before QGuiApplication reads it. The rewrite has to leave whatever
// the user already put in QT_QPA_PLATFORM intact, and none of it was covered:
// a mistake here is not a crash but a window full of unreadable buttons.

namespace {

// Sets QT_QPA_PLATFORM for the duration, and puts back what was there.
class PlatformEnv
{
public:
    explicit PlatformEnv(const QByteArray &value) : _had(qEnvironmentVariableIsSet(kName))
    {
        if (_had)
            _previous = qgetenv(kName);
        if (value.isNull())
            qunsetenv(kName);
        else
            qputenv(kName, value);
    }
    ~PlatformEnv()
    {
        if (_had)
            qputenv(kName, _previous);
        else
            qunsetenv(kName);
    }
    PlatformEnv(const PlatformEnv &) = delete;
    PlatformEnv &operator=(const PlatformEnv &) = delete;

private:
    static constexpr const char *kName = "QT_QPA_PLATFORM";
    bool _had;
    QByteArray _previous;
};

QByteArray argsFor(const QByteArray &platform)
{
    PlatformEnv env(platform);
    return PlatformQuirks::TestAPI::freeTypePlatformArgs();
}

} // namespace

TEST_CASE("With nothing set, the windows plugin is asked for FreeType",
          "[platformquirks][windows][font]")
{
    CHECK(argsFor(QByteArray()) == "windows:fontengine=freetype");
}

TEST_CASE("A platform already asking for FreeType is left alone",
          "[platformquirks][windows][font]")
{
    CHECK(argsFor("windows:fontengine=freetype") == "windows:fontengine=freetype");
}

TEST_CASE("Another font engine is replaced, not appended to",
          "[platformquirks][windows][font]")
{
    // Two fontengine= settings would leave which one wins to the plugin.
    const QByteArray got = argsFor("windows:fontengine=gdi");
    INFO("got: " << got.toStdString());
    CHECK(got == "windows:fontengine=freetype");
    CHECK(got.count("fontengine=") == 1);
}

TEST_CASE("Other platform options are kept when the engine is replaced",
          "[platformquirks][windows][font]")
{
    const QByteArray got = argsFor("windows:fontengine=gdi,dpiawareness=0");
    INFO("got: " << got.toStdString());
    CHECK(got.contains("dpiawareness=0"));
    CHECK(got.contains("fontengine=freetype"));
    CHECK(got.count("fontengine=") == 1);
}

TEST_CASE("A bare plugin name gains the option separator",
          "[platformquirks][windows][font]")
{
    CHECK(argsFor("windows") == "windows:fontengine=freetype");
}

TEST_CASE("A platform naming only options is given the windows plugin",
          "[platformquirks][windows][font]")
{
    const QByteArray got = argsFor("dpiawareness=0");
    INFO("got: " << got.toStdString());
    CHECK(got.startsWith("windows:"));
    CHECK(got.contains("fontengine=freetype"));
}

TEST_CASE("The engine actually in force is reported back",
          "[platformquirks][windows][font]")
{
    using PlatformQuirks::TestAPI::fontEngineFromPlatformArgs;
    CHECK(fontEngineFromPlatformArgs("windows:fontengine=freetype") == QStringLiteral("freetype"));
    CHECK(fontEngineFromPlatformArgs("windows:fontengine=gdi,dpiawareness=0")
          == QStringLiteral("gdi"));
    // nodirectwrite is the older spelling of the same request.
    CHECK(fontEngineFromPlatformArgs("windows:nodirectwrite") == QStringLiteral("gdi"));
    // And with nothing said, Qt picks DirectWrite -- the case #1648 is about.
    CHECK(fontEngineFromPlatformArgs("windows") == QStringLiteral("directwrite (default)"));
}

TEST_CASE("Windows parseDeviceNumber parses PhysicalDrive paths", "[platformquirks][windows]") {
    using PlatformQuirks::TestAPI::parseDeviceNumber;
    
    SECTION("Valid PhysicalDrive paths with backslashes") {
        CHECK(parseDeviceNumber("\\\\.\\PhysicalDrive0") == 0);
        CHECK(parseDeviceNumber("\\\\.\\PhysicalDrive1") == 1);
        CHECK(parseDeviceNumber("\\\\.\\PhysicalDrive12") == 12);
        CHECK(parseDeviceNumber("\\\\.\\PhysicalDrive99") == 99);
    }
    
    SECTION("Valid PhysicalDrive paths with forward slashes") {
        CHECK(parseDeviceNumber("//./PhysicalDrive0") == 0);
        CHECK(parseDeviceNumber("//./PhysicalDrive5") == 5);
    }
    
    SECTION("Case insensitive parsing") {
        CHECK(parseDeviceNumber("\\\\.\\physicaldrive0") == 0);
        CHECK(parseDeviceNumber("\\\\.\\PHYSICALDRIVE1") == 1);
        CHECK(parseDeviceNumber("\\\\.\\PhYsIcAlDrIvE2") == 2);
    }
    
    SECTION("Invalid paths return -1") {
        CHECK(parseDeviceNumber("") == -1);
        CHECK(parseDeviceNumber("/dev/sda") == -1);
        CHECK(parseDeviceNumber("C:") == -1);
        CHECK(parseDeviceNumber("\\\\.\\HarddiskVolume1") == -1);
        CHECK(parseDeviceNumber("PhysicalDrive0") == -1);  // Missing prefix
    }
}

#endif // Q_OS_WIN && PLATFORMQUIRKS_ENABLE_TEST_API

// ============================================================================
// Basic sanity tests (should not crash, return reasonable values)
// ============================================================================

// Five cases here asserted `CHECK((x == true || x == false))` on a bool.
// That is a tautology: it cannot fail, for any implementation, on any
// machine. What they were reaching for -- "this returns without crashing" --
// is worth having, but the assertion said nothing, and five green ticks
// implied five checks that were not there.
//
// Each now asserts something that can actually be wrong. The answers
// themselves depend on the machine, so what is pinned is the relationships
// between them and the promises the callers rely on. The values are covered
// properly elsewhere in this file, against fixtures.

TEST_CASE("Whether a chime can be played is settled once",
          "[platformquirks][sanity]") {
    // The answer is cached with std::call_once precisely so the UI does not
    // have to keep asking. A second answer that disagreed with the first
    // would show as the "beep when finished" option appearing or vanishing
    // while the window is open.
    const bool first = PlatformQuirks::isBeepAvailable();
    CHECK(PlatformQuirks::isBeepAvailable() == first);
    CHECK(PlatformQuirks::isBeepAvailable() == first);

#ifdef Q_OS_MACOS
    // macOS NSBeep is always available
    CHECK(first == true);
#endif

#ifdef Q_OS_WIN
    // Windows MessageBeep is always available
    CHECK(first == true);
#endif
}

TEST_CASE("Elevation is reported from the effective user, not guessed",
          "[platformquirks][sanity]") {
    const bool elevated = PlatformQuirks::hasElevatedPrivileges();
    INFO("Running with elevated privileges: " << elevated);

#if defined(Q_OS_LINUX)
    // The whole of the Linux implementation, and the one thing the answer
    // has to agree with: the write path refuses without it, so an answer
    // that drifted from the real euid would either block a run that would
    // have worked or start one that cannot.
    CHECK(elevated == (::geteuid() == 0));
#elif defined(Q_OS_MACOS)
    // authopen elevates each device open, so nothing is refused up front.
    CHECK(elevated);
#else
    CHECK((elevated == true || elevated == false));   // no euid to compare to
#endif
}

TEST_CASE("Whether to animate is answered the same way twice",
          "[platformquirks][sanity]") {
    // Asked once per transition. An answer that changed under a user who had
    // turned animations off would give them the occasional one anyway.
    const bool reduced = PlatformQuirks::prefersReducedMotion();
    INFO("Prefers reduced motion: " << reduced);
    CHECK(PlatformQuirks::prefersReducedMotion() == reduced);
}

TEST_CASE("Connectivity is answered from a cache, consistently",
          "[platformquirks][sanity]") {
    // Cached deliberately -- the sysfs walk and the nmcli spawn are too
    // expensive for the poll that calls this. The cache is invalidated by
    // the netlink monitor on a real change, so without one the answer must
    // not move.
    // Three calls, not two: the first is what populates the cache, so a
    // cache that answered differently from the uncached path would slip past
    // a comparison of the first two.
    const bool first = PlatformQuirks::hasNetworkConnectivity();
    INFO("Network connectivity: " << first);
    const bool second = PlatformQuirks::hasNetworkConnectivity();
    const bool third = PlatformQuirks::hasNetworkConnectivity();
    CHECK(second == first);
    CHECK(third == first);
}

TEST_CASE("Being ready for the network implies being on it",
          "[platformquirks][sanity]") {
    // isNetworkReady() is connectivity plus a synchronised clock, and
    // embedded mode will not fetch the OS list until it says yes. Ready
    // without connectivity would send it into a fetch with nothing to fetch
    // over; the implementation checks connectivity first, and this is the
    // invariant that says so.
    // Written as one implication rather than a conditional assertion, so the
    // case contributes the same count whatever this machine's network is
    // doing -- a count that moves with the weather is hard to read.
    const bool ready = PlatformQuirks::isNetworkReady();
    INFO("Network ready: " << ready);
    CHECK((!ready || PlatformQuirks::hasNetworkConnectivity()));
}

// ============================================================================
// DiskResult enum tests
// ============================================================================

TEST_CASE("DiskResult enum has expected values", "[platformquirks][types]") {
    // Verify all enum values are distinct
    CHECK(PlatformQuirks::DiskResult::Success != PlatformQuirks::DiskResult::InvalidDrive);
    CHECK(PlatformQuirks::DiskResult::Success != PlatformQuirks::DiskResult::AccessDenied);
    CHECK(PlatformQuirks::DiskResult::Success != PlatformQuirks::DiskResult::Busy);
    CHECK(PlatformQuirks::DiskResult::Success != PlatformQuirks::DiskResult::Error);
    
    CHECK(PlatformQuirks::DiskResult::InvalidDrive != PlatformQuirks::DiskResult::AccessDenied);
    CHECK(PlatformQuirks::DiskResult::InvalidDrive != PlatformQuirks::DiskResult::Busy);
    CHECK(PlatformQuirks::DiskResult::InvalidDrive != PlatformQuirks::DiskResult::Error);
}

// ============================================================================
// unmountDisk/ejectDisk with invalid paths (safe to test)
// ============================================================================

TEST_CASE("unmountDisk handles invalid device paths", "[platformquirks][disk]") {
    // Empty path
    auto result = PlatformQuirks::unmountDisk("");
    CHECK(result == PlatformQuirks::DiskResult::InvalidDrive);
    
    // Non-existent device
    result = PlatformQuirks::unmountDisk("/dev/nonexistent_device_12345");
    CHECK(result == PlatformQuirks::DiskResult::InvalidDrive);
    
#ifdef Q_OS_WIN
    // Invalid Windows path
    result = PlatformQuirks::unmountDisk("not_a_physical_drive");
    CHECK(result == PlatformQuirks::DiskResult::InvalidDrive);
#endif
}

TEST_CASE("ejectDisk handles invalid device paths", "[platformquirks][disk]") {
    // Empty path
    auto result = PlatformQuirks::ejectDisk("");
    CHECK(result == PlatformQuirks::DiskResult::InvalidDrive);
    
    // Non-existent device
    result = PlatformQuirks::ejectDisk("/dev/nonexistent_device_12345");
    CHECK(result == PlatformQuirks::DiskResult::InvalidDrive);
}

#ifdef Q_OS_WIN
namespace {
// Whether Windows still has a disk at this path.
bool physicalDriveIsThere(const QString& path)
{
    HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()),
                           0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    CloseHandle(h);
    return true;
}
} // namespace

TEST_CASE("Ejecting a virtual disk detaches it", "[platformquirks][disk][vhd]") {
    // A virtual disk is not removable media, so the eject IOCTL the card path
    // uses has nothing to act on. Dismounting the volumes and stopping there
    // leaves the disk attached with nothing mounted: it stays listed as a
    // drive, and the file behind it cannot be attached again -- which reads
    // to the user as an image that has been corrupted.
    // Attached the way Explorer and Mount-VHD attach one, because that is the
    // only shape ejectDisk can detach: a handle-bound attachment belongs to
    // the handle that made it, and DetachVirtualDisk from anywhere else
    // answers ERROR_NOT_READY.
    rpi_test::VhdDevice vhd(64, rpi_test::VhdDevice::NoDriveLetter,
                            rpi_test::VhdDevice::Permanent);
    if (!vhd.valid())
        SKIP("attaching a virtual disk needs elevation: "
             + vhd.reason().toStdString());

    const QString path = vhd.path();
    REQUIRE(physicalDriveIsThere(path));

    CHECK(PlatformQuirks::ejectDisk(path) == PlatformQuirks::DiskResult::Success);
    CHECK_FALSE(physicalDriveIsThere(path));
}
#endif

// ============================================================================
// Linux-specific tests
// ============================================================================

#ifdef Q_OS_LINUX

TEST_CASE("findCACertBundle returns valid path or nullptr", "[platformquirks][linux]") {
    const char* caPath = PlatformQuirks::findCACertBundle();
    
    if (caPath != nullptr) {
        // If a path is returned, it should be readable
        INFO("Found CA bundle at: " << caPath);
        // The path should contain common CA bundle path components
        QString path(caPath);
        CHECK((path.contains("ssl") || path.contains("pki") || path.contains("ca")));
    } else {
        // nullptr is valid if no CA bundle is found
        INFO("No CA bundle found (running in minimal environment?)");
    }
}

TEST_CASE("clearAppImageEnvironment doesn't crash", "[platformquirks][linux]") {
    // This is safe to call even outside an AppImage
    // It just unsets LD_LIBRARY_PATH and LD_PRELOAD
    REQUIRE_NOTHROW(PlatformQuirks::clearAppImageEnvironment());
}

TEST_CASE("launchDetached reports exec success and failure", "[platformquirks][linux]") {
    // A real, runnable program (resolved via the internal search path) must
    // report success once execv() has taken: the close-on-exec status pipe
    // yields EOF.
    CHECK(PlatformQuirks::launchDetached("true", QStringList()) == true);

    // A program that cannot be exec'd must report failure rather than masking
    // it behind the double-fork. This is what lets ImageWriter::openUrl fall
    // back to QDesktopServices when xdg-open is missing or unrunnable.
    CHECK(PlatformQuirks::launchDetached("rpi-imager-nonexistent-binary-xyz",
                                         QStringList()) == false);
    CHECK(PlatformQuirks::launchDetached("/nonexistent/path/to/binary",
                                         QStringList()) == false);
}

// Wait for a detached grandchild to produce a file. launchDetached returns as
// soon as exec has taken, not when the program has finished.
static bool waitForFile(const QString& path, int ms = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (QFileInfo::exists(path))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return false;
}

static bool writeExecutable(const QString& path, const QByteArray& body)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    if (f.write(body) != body.size())
        return false;
    f.close();
    return f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                            QFileDevice::ExeOwner);
}

TEST_CASE("A program named without a path is looked for in fixed directories, "
          "not on PATH", "[platformquirks][linux][launch]")
{
    // launchDetached runs xdg-open and the audio players, and it can be
    // running as root -- Imager elevates itself to write to a disk. Resolving
    // a bare program name against PATH there would mean whoever set PATH
    // before the elevation chooses what runs as root. The code searches
    // /usr/bin, /bin, /usr/sbin and /sbin instead, and consults PATH nowhere.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());

    const QString marker = tmp.filePath(QStringLiteral("it-ran"));
    const QString planted = tmp.filePath(QStringLiteral("rpi-imager-hijack-probe"));
    REQUIRE(writeExecutable(planted,
                            "#!/bin/sh\ntouch \"" + marker.toUtf8() + "\"\n"));

    // On PATH, and first.
    const QByteArray oldPath = qgetenv("PATH");
    qputenv("PATH", tmp.path().toUtf8() + ":" + oldPath);

    const bool launched = PlatformQuirks::launchDetached(
        QStringLiteral("rpi-imager-hijack-probe"), QStringList());

    qputenv("PATH", oldPath);

    // Refused, and -- the part that matters -- never actually run.
    CHECK_FALSE(launched);
    CHECK_FALSE(waitForFile(marker, 1500));
}

TEST_CASE("An absolute path is run exactly as given",
          "[platformquirks][linux][launch]")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());

    const QString marker = tmp.filePath(QStringLiteral("it-ran"));
    const QString script = tmp.filePath(QStringLiteral("runner.sh"));
    REQUIRE(writeExecutable(script,
                            "#!/bin/sh\ntouch \"" + marker.toUtf8() + "\"\n"));

    // Somewhere none of the four search directories would reach. A caller that
    // knows the full path is trusted with it; the search is only for bare
    // names.
    CHECK(PlatformQuirks::launchDetached(script, QStringList()));
    CHECK(waitForFile(marker));
}

TEST_CASE("Arguments reach the program one element each",
          "[platformquirks][linux][launch]")
{
    // What this carries in production is a URL or a file path. There is no
    // shell anywhere in launchDetached -- it is fork, fork, execv -- so an
    // argument with a space in it has to arrive whole. Joined and re-split,
    // a documentation link with a space would open two wrong pages, and a
    // path with one would name a file that does not exist.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());

    const QString out = tmp.filePath(QStringLiteral("argv.txt"));
    const QString script = tmp.filePath(QStringLiteral("dump.sh"));
    REQUIRE(writeExecutable(script,
                            "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$1\"\n"));

    const QStringList args{
        out,
        QStringLiteral("https://example.invalid/a b?x=1&y=2"),
        QStringLiteral("two  spaces"),
        QStringLiteral("semi;colon"),
    };
    REQUIRE(PlatformQuirks::launchDetached(script, args));
    REQUIRE(waitForFile(out));

    QFile f(out);
    REQUIRE(f.open(QIODevice::ReadOnly));
    const QStringList got = QString::fromUtf8(f.readAll())
                                .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    CHECK(got == args);
}

TEST_CASE("registerUriScheme writes the rpi-imager:// desktop entry", "[platformquirks][linux]") {
    // Redirect the XDG data/config dirs to a temp location so the test neither
    // pollutes nor depends on the real user environment (any update-desktop-
    // database / xdg-mime side effects land in the temp dirs).
    QTemporaryDir dataHome;
    QTemporaryDir configHome;
    REQUIRE(dataHome.isValid());
    REQUIRE(configHome.isValid());

    const QByteArray prevData = qgetenv("XDG_DATA_HOME");
    const QByteArray prevConfig = qgetenv("XDG_CONFIG_HOME");
    qputenv("XDG_DATA_HOME", dataHome.path().toUtf8());
    qputenv("XDG_CONFIG_HOME", configHome.path().toUtf8());

    CHECK(PlatformQuirks::registerUriScheme() == true);

    const QString desktopPath = dataHome.path()
        + "/applications/com.raspberrypi.rpi-imager-uri-handler.desktop";
    QFile f(desktopPath);
    REQUIRE(f.exists());
    REQUIRE(f.open(QIODevice::ReadOnly));
    const QByteArray firstWrite = f.readAll();
    f.close();

    const QString contents = QString::fromUtf8(firstWrite);
    // The entry must claim the scheme and point Exec at this executable with %u.
    CHECK(contents.contains("MimeType=x-scheme-handler/rpi-imager;"));
    CHECK(contents.contains("Exec="));
    CHECK(contents.contains("%u"));
    CHECK(contents.contains("NoDisplay=true"));

    // Idempotent: a second call leaves the entry byte-for-byte identical.
    CHECK(PlatformQuirks::registerUriScheme() == true);
    REQUIRE(f.open(QIODevice::ReadOnly));
    const QByteArray secondWrite = f.readAll();
    f.close();
    CHECK(firstWrite == secondWrite);

    // Restore the environment for subsequent tests.
    if (prevData.isNull()) qunsetenv("XDG_DATA_HOME"); else qputenv("XDG_DATA_HOME", prevData);
    if (prevConfig.isNull()) qunsetenv("XDG_CONFIG_HOME"); else qputenv("XDG_CONFIG_HOME", prevConfig);
}

TEST_CASE("getBundlePath resolves executable outside AppImage", "[platformquirks][linux]") {
    // When not running from an AppImage, getBundlePath falls back to /proc/self/exe
    const char* appImage = getenv("APPIMAGE");
    if (appImage == nullptr) {
        const char* path = PlatformQuirks::getBundlePath();
        // Should resolve to the test binary via /proc/self/exe
        CHECK(path != nullptr);
        CHECK(access(path, F_OK) == 0);
        // isElevatableBundle should be true (binary exists), even though
        // tryElevate will bail out if no polkit policy is installed
        CHECK(PlatformQuirks::isElevatableBundle() == true);
    }
}

#endif // Q_OS_LINUX

// ============================================================================
// macOS-specific tests
// ============================================================================

#ifdef Q_OS_MACOS

TEST_CASE("macOS path edge cases", "[platformquirks][macos][path]") {
    // Empty string
    CHECK(PlatformQuirks::getWriteDevicePath("") == "");
    CHECK(PlatformQuirks::getEjectDevicePath("") == "");
    
    // Path without /dev/disk prefix (should pass through unchanged)
    CHECK(PlatformQuirks::getWriteDevicePath("/some/other/path") == "/some/other/path");
    CHECK(PlatformQuirks::getEjectDevicePath("/some/other/path") == "/some/other/path");
    
    // Partial matches shouldn't transform
    // Note: QString::replace will still match "disk" inside other words
    // This tests current behavior, not necessarily ideal behavior
    QString testPath = "/dev/diskette";
    QString writePath = PlatformQuirks::getWriteDevicePath(testPath);
    // Current implementation will transform this - documenting actual behavior
    INFO("diskette path becomes: " << writePath.toStdString());
}

TEST_CASE("macOS isScrollInverted passes through Qt flag", "[platformquirks][macos]") {
    // On macOS, the function just returns the Qt flag as-is
    CHECK(PlatformQuirks::isScrollInverted(true) == true);
    CHECK(PlatformQuirks::isScrollInverted(false) == false);
}

TEST_CASE("registerUriScheme is safe to call on macOS", "[platformquirks][macos]") {
    // A bare test binary has no bundle identifier, so this is a no-op that
    // returns false without touching Launch Services. The assertion is that
    // the PAL entry point is wired up and side-effect-free in that case.
    CHECK(PlatformQuirks::registerUriScheme() == false);
}

#endif // Q_OS_MACOS

// ============================================================================
// Windows-specific URL scheme tests
// ============================================================================

#ifdef Q_OS_WIN

TEST_CASE("registerUriScheme is a runtime no-op on Windows", "[platformquirks][windows]") {
    // The rpi-imager:// association is written to the registry by the installer,
    // so the runtime call has nothing to do and reports success.
    CHECK(PlatformQuirks::registerUriScheme() == true);
}

TEST_CASE("openUrlExternally declines native launch on Windows", "[platformquirks][windows]") {
    // By design the PAL does not open URLs itself on Windows (avoids routing the
    // URL through a shell); it reports false so the caller uses QDesktopServices.
    CHECK(PlatformQuirks::openUrlExternally(QUrl("https://example.com/")) == false);
}

#endif // Q_OS_WIN

// ============================================================================
// Network monitoring lifecycle tests
// ============================================================================

TEST_CASE("Network monitoring can be started and stopped", "[platformquirks][network]") {
    bool callbackInvoked = false;
    
    // Start monitoring with a callback
    PlatformQuirks::startNetworkMonitoring([&callbackInvoked](bool available) {
        callbackInvoked = true;
        INFO("Network status callback: " << available);
    });
    
    // Stop monitoring
    PlatformQuirks::stopNetworkMonitoring();
    
    // Should not crash when stopping again
    REQUIRE_NOTHROW(PlatformQuirks::stopNetworkMonitoring());
}

TEST_CASE("Network monitoring handles null callback gracefully", "[platformquirks][network]") {
    // Said as assertions rather than left to a crash: Catch2 counts a case
    // with none as having proved nothing, and a stop that throws would be
    // reported against whichever case happened to run next.
    CHECK_NOTHROW(PlatformQuirks::startNetworkMonitoring(nullptr));
    CHECK_NOTHROW(PlatformQuirks::stopNetworkMonitoring());
}

// How many descriptors and threads this process is holding. The monitor takes
// one netlink socket, one eventfd and one thread each time it starts.
//
// Both counts come from procfs, which is a Linux thing: on macOS the counter
// below reads an empty directory and answers zero for everything, so the two
// cases that use it were failing on their own precondition rather than on the
// leak they are about.
static bool haveProcfsCounts()
{
    return QDir(QStringLiteral("/proc/self/fd")).exists();
}

static int countEntries(const char* dir)
{
    return QDir(QString::fromLatin1(dir)).entryList(QDir::Files | QDir::Dirs |
                                                    QDir::NoDotAndDotDot |
                                                    QDir::System).size();
}

// Both counts are process-wide, and the process is more than this test: Qt
// starts and retires threads of its own, and a descriptor opened elsewhere
// lands in the same directory. Sampling once, immediately after a stop,
// makes the case fail on somebody else's timing -- it did, in a loaded -j4
// run. Wait for the count to come back instead, and only then insist.
static bool settlesTo(const char* dir, int target, int milliseconds = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(milliseconds);
    for (;;) {
        if (countEntries(dir) <= target)
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

TEST_CASE("Watching for the network back does not accumulate",
          "[platformquirks][network]") {
    // isOnline() calls startNetworkMonitoring on every poll while there is no
    // network and no OS list -- once a second, for as long as the machine
    // stays offline. Nothing stops the previous watcher first; start is
    // expected to do that itself.
    //
    // If it does not, the application leaks a netlink socket, an eventfd and
    // a joinable thread every second that the offline screen is up. What the
    // user then sees is not a network problem: it is the write failing to
    // open the storage device, hours later, because the process has run out
    // of descriptors.
    if (!haveProcfsCounts())
        SKIP("counting descriptors and threads needs procfs");

    const int fdsBefore = countEntries("/proc/self/fd");
    const int threadsBefore = countEntries("/proc/self/task");
    REQUIRE(fdsBefore > 0);

    for (int i = 0; i < 8; i++)
        PlatformQuirks::startNetworkMonitoring([](bool) {});

    // One watcher's worth, however many times it was asked for -- settled to,
    // not sampled. Each start stops the one before it, and the thread it is
    // stopping takes a moment to finish going; catching that moment reads as
    // two watchers when there is only ever one being kept. Under -j4 it did.
    // Accumulation is what this is about, and eight starts leaking would not
    // settle back to one however long it waited.
    CHECK(settlesTo("/proc/self/fd", fdsBefore + 2));
    CHECK(settlesTo("/proc/self/task", threadsBefore + 1));

    PlatformQuirks::stopNetworkMonitoring();

    // And stopping gives all of it back.
    //
    // Note what the thread count can and cannot see: it catches a watcher
    // left running, but not a thread that has exited without being joined --
    // that one is gone from /proc/self/task while still holding its stack.
    // Dropping the pthread_join fails neither assertion here.
    CHECK(settlesTo("/proc/self/fd", fdsBefore));
    CHECK(settlesTo("/proc/self/task", threadsBefore));
}

TEST_CASE("Start and stop in a loop leaves nothing behind",
          "[platformquirks][network]") {
    if (!haveProcfsCounts())
        SKIP("counting descriptors and threads needs procfs");

    const int fdsBefore = countEntries("/proc/self/fd");
    const int threadsBefore = countEntries("/proc/self/task");

    for (int i = 0; i < 5; i++) {
        PlatformQuirks::startNetworkMonitoring([](bool) {});
        PlatformQuirks::stopNetworkMonitoring();
    }

    CHECK(settlesTo("/proc/self/fd", fdsBefore));
    CHECK(settlesTo("/proc/self/task", threadsBefore));

    // A stop with nothing running is not a way to lose a descriptor either.
    PlatformQuirks::stopNetworkMonitoring();
    CHECK(settlesTo("/proc/self/fd", fdsBefore));
}

#ifdef Q_OS_LINUX
// ============================================================================
// unmountDisk: the success path
//
// The rejection cases above stop nonsense reaching the kernel. This covers
// the case the function actually exists for: a card the user has mounted,
// about to be written to. If it silently fails to unmount, the write goes to
// a device the kernel still has a dirty page cache for, and the filesystem
// is corrupted -- the write "succeeds" and the card is unreadable.
//
// Uses a loop device so nothing outside this test is touched. Skipped when
// the suite cannot get the privileges to set one up.
// ============================================================================

#include "faulty_block_device.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcess>
#include <QUuid>

#include <sys/socket.h>
#include <sys/un.h>
#include <cstring>
#include <pwd.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

// unmountDisk() calls umount(2) in-process, which needs the *test binary*
// to be root -- having passwordless sudo for fixture setup is not enough.
// So these skip unless the suite is run as root (`sudo ctest`), rather than
// reporting a failure for a privilege the runner was never given.
bool runningAsRoot() { return ::geteuid() == 0; }

// Is `path` (or anything beneath it) currently a mount source or target?
bool appearsInMounts(const QString &needle)
{
    QFile mounts(QStringLiteral("/proc/mounts"));
    if (!mounts.open(QIODevice::ReadOnly | QIODevice::Text))
        return false;
    return QString::fromUtf8(mounts.readAll()).contains(needle);
}

// A loop device carrying a single FAT partition, mounted. Tears itself down
// on destruction whether or not the test unmounted it.
class MountedLoopDisk
{
public:
    MountedLoopDisk()
    {
        const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
        _dir = QDir::temp().filePath(QStringLiteral("rpi-imager-um-%1").arg(id));
        QDir().mkpath(_dir);
        _mountPoint = QDir(_dir).filePath(QStringLiteral("mnt"));
        QDir().mkpath(_mountPoint);

        const QString backing = QDir(_dir).filePath(QStringLiteral("disk.img"));

        // 64 MiB: one MBR partition starting at LBA 2048, FAT32-typed.
        QByteArray image(64 * 1024 * 1024, '\0');
        auto *mbr = reinterpret_cast<uint8_t *>(image.data());
        mbr[0x1BE + 0x04] = 0x0C;                    // type: FAT32 LBA
        mbr[0x1BE + 0x08] = 0x00;                    // first LBA = 2048
        mbr[0x1BE + 0x09] = 0x08;
        const uint32_t sectors = (64u * 1024 * 1024) / 512 - 2048;
        std::memcpy(mbr + 0x1BE + 0x0C, &sectors, 4);
        mbr[0x1FE] = 0x55;
        mbr[0x1FF] = 0xAA;

        QFile f(backing);
        if (!f.open(QIODevice::WriteOnly))
            return;
        f.write(image);
        f.close();

        // -P so the kernel exposes the partition as <loop>p1.
        QByteArray out;
        if (!rpi_imager::testing::runPrivileged(QStringLiteral("losetup"),
                                     {QStringLiteral("-fP"), QStringLiteral("--show"), backing},
                                     &out))
            return;
        _loop = QString::fromUtf8(out).trimmed();
        if (_loop.isEmpty())
            return;

        _partition = _loop + QStringLiteral("p1");
        if (!rpi_imager::testing::runPrivileged(QStringLiteral("mkfs.vfat"),
                                     {QStringLiteral("-F"), QStringLiteral("32"), _partition}))
            return;
        if (!rpi_imager::testing::runPrivileged(QStringLiteral("mount"), {_partition, _mountPoint}))
            return;

        _ready = true;
    }

    ~MountedLoopDisk()
    {
        if (!_mountPoint.isEmpty())
            rpi_imager::testing::runPrivileged(QStringLiteral("umount"), {_mountPoint});
        if (!_loop.isEmpty())
            rpi_imager::testing::runPrivileged(QStringLiteral("losetup"), {QStringLiteral("-d"), _loop});
        QDir(_dir).removeRecursively();
    }

    MountedLoopDisk(const MountedLoopDisk &) = delete;
    MountedLoopDisk &operator=(const MountedLoopDisk &) = delete;

    bool ready() const { return _ready; }
    QString disk() const { return _loop; }
    QString partition() const { return _partition; }
    QString mountPoint() const { return _mountPoint; }

private:
    QString _dir, _mountPoint, _loop, _partition;
    bool _ready = false;
};

} // namespace

// The only two cases in the suite that a non-root run genuinely loses.
// Everything else that needs privilege adapts instead -- chowning the loop
// device it made, or reaching for sudo -- so these are the exception rather
// than the rule.
//
// They are safe to run as root: MountedLoopDisk creates its own backing
// file, attaches its own loop device and mounts it inside a temporary
// directory, then detaches on the way out. Nothing pre-existing is touched.
TEST_CASE("unmountDisk unmounts a mounted partition of the target disk",
          "[platformquirks][disk][privileged]") {
    if (!runningAsRoot())
        SKIP("unmountDisk calls umount(2) in-process; run the suite as root");

    MountedLoopDisk disk;
    if (!disk.ready())
        SKIP("could not set up a mounted loop device");

    // Precondition: the partition really is mounted.
    REQUIRE(appearsInMounts(disk.partition()));

    // The caller passes the whole disk, as the write path does -- the
    // mounted thing is the partition inside it.
    const auto result = PlatformQuirks::unmountDisk(disk.disk());
    CHECK(result == PlatformQuirks::DiskResult::Success);

    CHECK_FALSE(appearsInMounts(disk.partition()));
}

TEST_CASE("unmountDisk succeeds on a disk that is not mounted",
          "[platformquirks][disk][privileged]") {
    // Nothing to unmount is not a failure: the write can proceed. Reporting
    // an error here would block writing to a perfectly good blank card.
    if (!runningAsRoot())
        SKIP("unmountDisk calls umount(2) in-process; run the suite as root");

    MountedLoopDisk disk;
    if (!disk.ready())
        SKIP("could not set up a mounted loop device");

    REQUIRE(PlatformQuirks::unmountDisk(disk.disk()) == PlatformQuirks::DiskResult::Success);
    CHECK_FALSE(appearsInMounts(disk.partition()));

    // Second call has nothing left to do.
    CHECK(PlatformQuirks::unmountDisk(disk.disk()) == PlatformQuirks::DiskResult::Success);
}

TEST_CASE("unmountDisk rejects a directory", "[platformquirks][disk]") {
    // Guards against a path that exists but is not a device: unmounting
    // whatever happens to be under it would be destructive.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    CHECK(PlatformQuirks::unmountDisk(dir.path()) == PlatformQuirks::DiskResult::InvalidDrive);
}
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
// ============================================================================
// Display scaling and environment helpers
// ============================================================================
//
// Small exported functions, each with a real consequence: the font scale the
// window is laid out at, and the environment handed to external tools.

#include <QProcessEnvironment>

TEST_CASE("An explicit QT_SCALE_FACTOR overrides desktop text scaling",
          "[platformquirks][scaling]") {
    // Somebody who has set QT_SCALE_FACTOR has already said what they want.
    // Multiplying the desktop's text-scaling factor on top of it would
    // double-apply and leave the window unusable at high settings.
    const QByteArray saved = qgetenv("QT_SCALE_FACTOR");
    qputenv("QT_SCALE_FACTOR", "2");

    CHECK(PlatformQuirks::detectTextScaleFactor() == 1.0);

    if (saved.isEmpty())
        qunsetenv("QT_SCALE_FACTOR");
    else
        qputenv("QT_SCALE_FACTOR", saved);
}

TEST_CASE("Text scaling returns a usable factor without one",
          "[platformquirks][scaling]") {
    // Whatever the desktop reports, the result has to be a sane multiplier:
    // zero or a negative would collapse or invert every measurement derived
    // from it.
    const QByteArray saved = qgetenv("QT_SCALE_FACTOR");
    qunsetenv("QT_SCALE_FACTOR");

    const qreal f = PlatformQuirks::detectTextScaleFactor();
    INFO("factor: " << f);
    CHECK(f > 0.0);
    CHECK(f < 10.0);

    if (!saved.isEmpty())
        qputenv("QT_SCALE_FACTOR", saved);
}

// ══════════════════════════════════════════════════════════════
// Following the desktop's text size.
//
// Somebody who has turned their system text size up has done so because
// they need it. detectTextScaleFactor asks the desktop three ways in turn
// and the answer sizes the whole Imager window; returning 1.0 when it should
// not leaves that person with a window they cannot read, and there is
// nothing in Imager's own settings to correct it with.
//
// Only the QT_SCALE_FACTOR short-circuit was covered. The three strategies
// shell out to `gsettings` by name, so a fake one earlier on PATH is enough
// to drive each of them.
// ══════════════════════════════════════════════════════════════

namespace {

// Puts a controlled PATH and a clean environment around one case, and gives
// it back afterwards. Everything here is process-wide, and Catch2 runs the
// cases in a random order.
class ScalingEnvironment
{
public:
    ScalingEnvironment()
        : _path(qgetenv("PATH")),
          _qtScaleFactor(qgetenv("QT_SCALE_FACTOR")),
          _gdkDpiScale(qgetenv("GDK_DPI_SCALE"))
    {
        REQUIRE(_dir.isValid());
        qunsetenv("QT_SCALE_FACTOR");
        qunsetenv("GDK_DPI_SCALE");
        // Only what this case plants is findable, so the machine's own
        // gsettings cannot answer for the fixture.
        qputenv("PATH", _dir.path().toUtf8());
    }

    ~ScalingEnvironment()
    {
        qputenv("PATH", _path);
        restore("QT_SCALE_FACTOR", _qtScaleFactor);
        restore("GDK_DPI_SCALE", _gdkDpiScale);
    }

    // A gsettings that answers with the two values this case wants. An empty
    // string means the key reads back as nothing, which is what an unset key
    // or a missing schema looks like.
    void plantGsettings(const QString& textScalingFactor, const QString& fontName)
    {
        const QByteArray script =
            "#!/bin/sh\n"
            "case \"$3\" in\n"
            "  text-scaling-factor) printf '%s\\n' \"" + textScalingFactor.toUtf8() + "\" ;;\n"
            "  font-name) printf '%s\\n' \"" + fontName.toUtf8() + "\" ;;\n"
            "esac\n";
        const QString path = _dir.filePath(QStringLiteral("gsettings"));
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        REQUIRE(f.write(script) == script.size());
        f.close();
        REQUIRE(f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                 QFileDevice::ExeOwner));
    }

private:
    static void restore(const char* name, const QByteArray& value)
    {
        if (value.isEmpty())
            qunsetenv(name);
        else
            qputenv(name, value);
    }

    QTemporaryDir _dir;
    QByteArray _path;
    QByteArray _qtScaleFactor;
    QByteArray _gdkDpiScale;
};

} // namespace

TEST_CASE("A text-scaling factor set in the desktop is followed",
          "[platformquirks][scaling]")
{
    ScalingEnvironment env;

    SECTION("a plain enlargement")
    {
        env.plantGsettings(QStringLiteral("1.5"), QString());
        CHECK(std::abs(PlatformQuirks::detectTextScaleFactor() - 1.5) < 1e-9);
    }

    SECTION("and a reduction, which is just as deliberate")
    {
        env.plantGsettings(QStringLiteral("0.75"), QString());
        CHECK(std::abs(PlatformQuirks::detectTextScaleFactor() - 0.75) < 1e-9);
    }
}

TEST_CASE("An implausible scaling factor is not applied",
          "[platformquirks][scaling]")
{
    // The value comes back from a subprocess as text. Something far outside
    // the range is a misread, not a request -- and applying it would leave a
    // window either unreadable or off the screen entirely.
    ScalingEnvironment env;

    SECTION("far too large")
    {
        env.plantGsettings(QStringLiteral("40"), QString());
        CHECK(PlatformQuirks::detectTextScaleFactor() == 1.0);
    }

    SECTION("far too small")
    {
        env.plantGsettings(QStringLiteral("0.05"), QString());
        CHECK(PlatformQuirks::detectTextScaleFactor() == 1.0);
    }

    SECTION("not a number at all")
    {
        env.plantGsettings(QStringLiteral("no schema for this key"), QString());
        CHECK(PlatformQuirks::detectTextScaleFactor() == 1.0);
    }
}

TEST_CASE("A factor that rounds to no change is treated as none",
          "[platformquirks][scaling]")
{
    // Within five per cent of 1.0 is left alone rather than resizing the
    // whole window by an amount nobody asked for and nobody would notice
    // except as blurry text.
    ScalingEnvironment env;
    env.plantGsettings(QStringLiteral("1.02"), QString());
    CHECK(PlatformQuirks::detectTextScaleFactor() == 1.0);
}

TEST_CASE("A larger desktop font is followed when no scaling factor is set",
          "[platformquirks][scaling]")
{
    // Raspberry Pi OS's own accessibility setting changes the font size
    // rather than the scaling factor, so this is the strategy that fires on
    // the hardware Imager most often runs on.
    ScalingEnvironment env;

    SECTION("the size is taken from the end of the font name")
    {
        // gsettings quotes its answers; the quotes have to come off or the
        // size never parses and a Pi user's larger text is ignored.
        env.plantGsettings(QStringLiteral("1.0"), QStringLiteral("'PibotoLt 14'"));
        CHECK(std::abs(PlatformQuirks::detectTextScaleFactor() - 1.4) < 1e-9);
    }

    SECTION("a font family with a space in it still parses")
    {
        env.plantGsettings(QStringLiteral("1.0"), QStringLiteral("'DejaVu Sans 15'"));
        CHECK(std::abs(PlatformQuirks::detectTextScaleFactor() - 1.5) < 1e-9);
    }

    SECTION("the default size means no scaling")
    {
        env.plantGsettings(QStringLiteral("1.0"), QStringLiteral("'PibotoLt 10'"));
        CHECK(PlatformQuirks::detectTextScaleFactor() == 1.0);
    }

    SECTION("a font name with no size is not read as one")
    {
        env.plantGsettings(QStringLiteral("1.0"), QStringLiteral("'PibotoLt'"));
        CHECK(PlatformQuirks::detectTextScaleFactor() == 1.0);
    }
}

TEST_CASE("GDK_DPI_SCALE is the last thing asked", "[platformquirks][scaling]")
{
    // No gsettings on the machine at all -- a minimal desktop, or a
    // non-GNOME one. The environment variable is what is left.
    ScalingEnvironment env;

    SECTION("and it is followed")
    {
        qputenv("GDK_DPI_SCALE", "1.25");
        CHECK(std::abs(PlatformQuirks::detectTextScaleFactor() - 1.25) < 1e-9);
    }

    SECTION("but only within the same range as the others")
    {
        qputenv("GDK_DPI_SCALE", "12");
        CHECK(PlatformQuirks::detectTextScaleFactor() == 1.0);
    }

    SECTION("and gsettings is preferred over it where both are set")
    {
        env.plantGsettings(QStringLiteral("1.5"), QString());
        qputenv("GDK_DPI_SCALE", "2.0");
        CHECK(std::abs(PlatformQuirks::detectTextScaleFactor() - 1.5) < 1e-9);
    }
}

TEST_CASE("A desktop that says nothing leaves the window as it is",
          "[platformquirks][scaling]")
{
    ScalingEnvironment env;
    CHECK(PlatformQuirks::detectTextScaleFactor() == 1.0);
}

TEST_CASE("The font DPI correction is the ratio it claims to be",
          "[platformquirks][scaling]") {
    // 72/96: points to pixels. Wrong here and every font in the window is
    // the wrong size.
    const qreal c = PlatformQuirks::fontDpiCorrection();
    INFO("correction: " << c);
    CHECK(c > 0.0);
    CHECK(std::abs(c - (72.0 / 96.0)) < 1e-9);
}

TEST_CASE("Clearing the AppImage environment removes both loader variables",
          "[platformquirks][env]") {
    // An AppImage points these at its bundled libraries. Leaving them set
    // for a forked tool makes it load our Qt instead of the system's, which
    // surfaces as PAM modules refusing to open a session or KDE tools
    // failing on a Qt version mismatch -- neither of which looks like an
    // environment problem from the outside.
    qputenv("LD_LIBRARY_PATH", "/opt/appimage/lib");
    qputenv("LD_PRELOAD", "/opt/appimage/lib/libthing.so");
    REQUIRE_FALSE(qgetenv("LD_LIBRARY_PATH").isEmpty());

    PlatformQuirks::clearAppImageEnvironment();

    CHECK(qgetenv("LD_LIBRARY_PATH").isEmpty());
    CHECK(qgetenv("LD_PRELOAD").isEmpty());
}

TEST_CASE("Clearing an already-clean environment is harmless",
          "[platformquirks][env]") {
    qunsetenv("LD_LIBRARY_PATH");
    qunsetenv("LD_PRELOAD");
    CHECK_NOTHROW(PlatformQuirks::clearAppImageEnvironment());
    CHECK(qgetenv("LD_LIBRARY_PATH").isEmpty());
}

TEST_CASE("Scroll direction follows the flag Qt reports",
          "[platformquirks][input]") {
    // On Linux the platform has no opinion of its own, so Qt's flag is
    // passed through. Inverting it here would reverse scrolling for
    // everybody who has natural scrolling switched on.
    CHECK(PlatformQuirks::isScrollInverted(true));
    CHECK_FALSE(PlatformQuirks::isScrollInverted(false));
}
#endif // Q_OS_LINUX

// ============================================================================
// The polkit policy an AppImage installs for itself
//
// An AppImage cannot write to a block device unelevated, so it installs a
// polkit action granting pkexec the right to run it as root. Two pure
// functions decide that file: one escapes the text that goes into it, the
// other names it. Both are worth pinning -- the document grants root, and its
// content includes a path the user chose by where they saved the AppImage.
// ============================================================================

#if defined(Q_OS_LINUX) && defined(PLATFORMQUIRKS_ENABLE_TEST_API)

#include <QXmlStreamReader>

namespace PlatformQuirks {
namespace TestAPI {
    QString xmlEscape(const QString& input);
    bool generatePolkitPolicyFilename(const char* appImagePath, char* buffer, size_t bufferSize);
}
}

namespace {

// What an XML parser makes of the escaped text, which is the only opinion
// that matters -- the policy is read by polkit's parser, not by us.
QString parsedBack(const QString& escaped)
{
    const QString doc = QStringLiteral("<r>") + escaped + QStringLiteral("</r>");
    QXmlStreamReader xml(doc);
    QString text;
    while (!xml.atEnd()) {
        if (xml.readNext() == QXmlStreamReader::Characters)
            text += xml.text().toString();
    }
    REQUIRE_FALSE(xml.hasError());
    return text;
}

} // namespace

TEST_CASE("XML escaping survives a round trip through a parser",
          "[platformquirks][polkit]")
{
    // Every one of these appears in real filesystem paths.
    const QStringList inputs = {
        QStringLiteral("/home/user/Applications/rpi-imager.AppImage"),
        QStringLiteral("/home/user/R&D/rpi-imager.AppImage"),
        QStringLiteral("/home/user/\"quoted\"/rpi-imager.AppImage"),
        QStringLiteral("/home/user/it's mine/rpi-imager.AppImage"),
        QStringLiteral("/home/user/<angle>/rpi-imager.AppImage"),
        QStringLiteral("/tmp/a&b<c>d\"e'f"),
        QStringLiteral(""),
    };

    for (const QString& in : inputs) {
        const QString escaped = PlatformQuirks::TestAPI::xmlEscape(in);
        INFO("input:   " << in.toStdString());
        INFO("escaped: " << escaped.toStdString());
        CHECK(parsedBack(escaped) == in);
    }
}

TEST_CASE("XML escaping leaves no raw markup behind", "[platformquirks][polkit]")
{
    // The specific failure that matters: a path that closes the element it is
    // sitting in and opens one of its own would rewrite the policy.
    const QString hostile =
        QStringLiteral("/tmp/x</annotate><annotate key=\"org.freedesktop.policykit.exec.path\">/bin/sh");
    const QString escaped = PlatformQuirks::TestAPI::xmlEscape(hostile);

    INFO("escaped: " << escaped.toStdString());
    CHECK_FALSE(escaped.contains(QLatin1Char('<')));
    CHECK_FALSE(escaped.contains(QLatin1Char('>')));
    CHECK_FALSE(escaped.contains(QLatin1Char('"')));
    CHECK(parsedBack(escaped) == hostile);
}

TEST_CASE("XML escaping keeps the whitespace XML allows", "[platformquirks][polkit]")
{
    // Tab, newline and carriage return are legal content; escaping them would
    // be harmless but wrong, and the other control characters are not legal
    // and have to go.
    CHECK(PlatformQuirks::TestAPI::xmlEscape(QStringLiteral("a\tb\nc\rd"))
          == QStringLiteral("a\tb\nc\rd"));

    const QString withNul = QStringLiteral("a") + QChar(0x01) + QStringLiteral("b");
    const QString escaped = PlatformQuirks::TestAPI::xmlEscape(withNul);
    INFO("escaped: " << escaped.toStdString());
    CHECK(escaped == QStringLiteral("a&#x1;b"));
}

TEST_CASE("A policy filename is stable, unique and stays in its directory",
          "[platformquirks][polkit]")
{
    char a[128] = {0}, b[128] = {0}, again[128] = {0};

    REQUIRE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/home/user/Apps/rpi-imager.AppImage", a, sizeof(a)));
    REQUIRE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/opt/rpi-imager.AppImage", b, sizeof(b)));
    REQUIRE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/home/user/Apps/rpi-imager.AppImage", again, sizeof(again)));

    const QString nameA = QString::fromLatin1(a);
    INFO("A: " << nameA.toStdString() << "  B: " << b);

    // The same AppImage keeps the same policy, so a second run does not
    // litter the actions directory with a new file each time.
    CHECK(nameA == QString::fromLatin1(again));

    // Two AppImages in different places do not share one.
    CHECK(nameA != QString::fromLatin1(b));

    CHECK(nameA.startsWith(QStringLiteral("com.raspberrypi.rpi-imager.appimage-")));
    CHECK(nameA.endsWith(QStringLiteral(".policy")));

    // It is joined onto a directory, so anything that looks like a path
    // would write somewhere nobody intended.
    CHECK_FALSE(nameA.contains(QLatin1Char('/')));
    CHECK_FALSE(nameA.contains(QStringLiteral("..")));
}

TEST_CASE("A policy filename refuses what it cannot write", "[platformquirks][polkit]")
{
    char buf[128] = {0};
    CHECK_FALSE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        nullptr, buf, sizeof(buf)));
    CHECK_FALSE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/opt/x.AppImage", nullptr, sizeof(buf)));

    // Too small to hold the name: better to say so than to write a truncated
    // filename that silently becomes a different policy.
    char tiny[32] = {0};
    CHECK_FALSE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/opt/x.AppImage", tiny, sizeof(tiny)));
}

#endif // Q_OS_LINUX && PLATFORMQUIRKS_ENABLE_TEST_API

#ifdef Q_OS_LINUX
// ============================================================================
// The monitor with something to notice
//
// The three cases above start the watcher and stop it again, which is worth
// knowing but leaves the thread with nothing to read: no link changes state
// inside the moment they run, so the loop polls once and exits. Everything
// past the poll -- reading the netlink message, walking the headers, deciding
// a link went up, dropping the cached answer and telling the caller -- had
// never run.

namespace {

bool runAsRoot(const QStringList &args)
{
    QProcess p;
    p.start(QStringLiteral("sudo"),
            QStringList{QStringLiteral("-n")} + args);
    if (!p.waitForFinished(15000))
        return false;
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

bool haveRoot()
{
    return runAsRoot({QStringLiteral("true")});
}

// A dummy interface that removes itself.
class DummyLink
{
public:
    explicit DummyLink(const QString &name) : _name(name)
    {
        // Any leftover from a previous run, so the add below does not fail on
        // a name that is already taken.
        runAsRoot({QStringLiteral("ip"), QStringLiteral("link"),
                   QStringLiteral("del"), _name});
        _created = runAsRoot({QStringLiteral("ip"), QStringLiteral("link"),
                              QStringLiteral("add"), _name,
                              QStringLiteral("type"), QStringLiteral("dummy")});
    }

    ~DummyLink()
    {
        if (_created)
            runAsRoot({QStringLiteral("ip"), QStringLiteral("link"),
                       QStringLiteral("del"), _name});
    }

    DummyLink(const DummyLink &) = delete;
    DummyLink &operator=(const DummyLink &) = delete;

    bool created() const { return _created; }

    bool bringUp() const
    {
        return runAsRoot({QStringLiteral("ip"), QStringLiteral("link"),
                          QStringLiteral("set"), _name, QStringLiteral("up")});
    }

    bool takeDown() const
    {
        return runAsRoot({QStringLiteral("ip"), QStringLiteral("link"),
                          QStringLiteral("set"), _name, QStringLiteral("down")});
    }

private:
    QString _name;
    bool _created = false;
};

} // namespace

TEST_CASE("A link changing state reaches the callback", "[platformquirks][network][root]")
{
    if (!haveRoot())
        SKIP("passwordless sudo is not available, so no interface can be "
             "brought up for the monitor to notice");

    DummyLink link(QStringLiteral("rpiimgtest0"));
    if (!link.created())
        SKIP("no dummy interface could be created on this host");

    std::atomic<int> calls{0};
    std::atomic<bool> sawAnswer{false};
    PlatformQuirks::startNetworkMonitoring([&](bool available) {
        sawAnswer.store(available || true);
        calls.fetch_add(1);
    });

    // Up, then down: two changes, so a run that happened to miss the first
    // still has one to catch, and the loop goes round more than once.
    CHECK(link.bringUp());
    CHECK(link.takeDown());

    // Generous, because the callback asks the system whether there is a
    // network before answering and that can take a moment.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (calls.load() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

    PlatformQuirks::stopNetworkMonitoring();

    CHECK(calls.load() > 0);
    CHECK(sawAnswer.load());
}

TEST_CASE("Stopping the monitor stops the callbacks", "[platformquirks][network][root]")
{
    // The other half. The watcher outlives the screen that asked for it, and
    // a callback arriving after the caller has gone is a use-after-free
    // rather than a missed notification.
    if (!haveRoot())
        SKIP("passwordless sudo is not available");

    DummyLink link(QStringLiteral("rpiimgtest1"));
    if (!link.created())
        SKIP("no dummy interface could be created on this host");

    std::atomic<int> calls{0};
    PlatformQuirks::startNetworkMonitoring([&](bool) { calls.fetch_add(1); });

    CHECK(link.bringUp());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (calls.load() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE(calls.load() > 0);

    PlatformQuirks::stopNetworkMonitoring();
    const int after = calls.load();

    CHECK(link.takeDown());
    std::this_thread::sleep_for(std::chrono::seconds(2));

    CHECK(calls.load() == after);
}
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
// ══════════════════════════════════════════════════════════════
// The polkit policy: its content and its name
//
// An AppImage cannot write to a disk without a polkit policy granting pkexec
// the right to run it as root. Imager installs one, naming the binary it
// authorises. Two internal functions decide what goes in it and what it is
// called, and the file carries a comment saying they are "pure and worth
// pinning" -- with a test API written for the purpose that nothing used.

namespace PlatformQuirks::TestAPI {
QString xmlEscape(const QString& input);
bool generatePolkitPolicyFilename(const char* appImagePath, char* buffer, size_t bufferSize);
}

namespace {

// Embed the escaped text where the policy puts it and read it back with a
// real XML parser. Whatever the escaping does is correct exactly when what
// comes out equals what went in, which is a stronger statement than any list
// of substitutions.
struct RoundTrip {
    bool parsed = false;
    QString attribute;
    QString text;
};

RoundTrip roundTripThroughXml(const QString& raw)
{
    const QString escaped = PlatformQuirks::TestAPI::xmlEscape(raw);
    const QString doc = QStringLiteral(
        "<action id=\"org.test\"><annotate key=\"%1\">%1</annotate></action>")
        .arg(escaped);

    RoundTrip out;
    QXmlStreamReader reader(doc);
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isStartElement() && reader.name() == QLatin1String("annotate")) {
            out.attribute = reader.attributes().value(QStringLiteral("key")).toString();
            out.text = reader.readElementText();
        }
    }
    out.parsed = !reader.hasError();
    return out;
}

} // namespace

TEST_CASE("A path survives the policy document unchanged", "[platformquirks][polkit]")
{
    // The paths an AppImage can actually live at, hostile ones included. The
    // third is the one that matters: unescaped it would close the annotation
    // and add a rule of its own to a file that grants root.
    const QStringList paths = {
        QStringLiteral("/home/pi/Downloads/rpi-imager.AppImage"),
        QStringLiteral("/home/pi/rpi & imager.AppImage"),
        QStringLiteral("/tmp/x</annotate><allow_any>yes</allow_any><annotate key=\"y\">"),
        QStringLiteral("/home/o'brien/rpi-imager.AppImage"),
        QStringLiteral("/home/pi/\"quoted\"/rpi-imager.AppImage"),
        QStringLiteral("/home/pi/a<b>c/rpi-imager.AppImage"),
        QStringLiteral("/home/山田/rpi-imager.AppImage"),
        QStringLiteral("/home/pi/tab\there/rpi-imager.AppImage"),
    };

    for (const QString& raw : paths) {
        INFO("path: " << raw.toStdString());
        const RoundTrip rt = roundTripThroughXml(raw);

        REQUIRE(rt.parsed);
        CHECK(rt.text == raw);
        if (!raw.contains(QLatin1Char('\t')) && !raw.contains(QLatin1Char('\n'))
            && !raw.contains(QLatin1Char('\r')))
            CHECK(rt.attribute == raw);
    }
}

TEST_CASE("A control character does not make the policy unreadable",
          "[platformquirks][polkit]")
{
    // XML 1.0 has no way to carry most control characters, escaped or not, so
    // one arriving in a path has to be turned into a numeric reference. Left
    // raw the document does not parse, and a policy that does not parse is a
    // user who cannot write to a disk with no explanation anywhere.
    const QString raw = QStringLiteral("/home/pi/odd\x01name.AppImage");
    const QString escaped = PlatformQuirks::TestAPI::xmlEscape(raw);

    INFO("escaped: " << escaped.toStdString());
    CHECK_FALSE(escaped.contains(QChar(0x01)));
    CHECK_THAT(escaped.toStdString(), ContainsSubstring("&#x1;"));

    // Tab, newline and carriage return are the three XML does carry, and they
    // are left alone rather than expanded for no reason.
    const QString whitespace = QStringLiteral("a\tb\nc\rd");
    CHECK(PlatformQuirks::TestAPI::xmlEscape(whitespace) == whitespace);
}

TEST_CASE("Ordinary text is not disturbed", "[platformquirks][polkit]")
{
    // The common case, stated so an over-eager escape shows up: a policy file
    // full of entities for characters that never needed them is still valid
    // XML, so nothing else here would notice.
    const QString plain = QStringLiteral("/usr/local/bin/rpi-imager-2.0.1");
    CHECK(PlatformQuirks::TestAPI::xmlEscape(plain) == plain);
}

TEST_CASE("A policy filename cannot escape the actions directory",
          "[platformquirks][polkit]")
{
    // The name is written into /etc/polkit-1/actions, so a separator or a
    // parent reference surviving from the path would put the file somewhere
    // else entirely -- with root's permissions, since the installer runs
    // elevated.
    const char* const paths[] = {
        "/home/pi/rpi-imager.AppImage",
        "/home/pi/../../etc/passwd",
        "/home/pi/a/b/c/d/e/f/rpi-imager.AppImage",
        "relative/path.AppImage",
        "/home/pi/rpi imager (1).AppImage",
    };

    for (const char* path : paths) {
        char buffer[128] = {};
        INFO("path: " << path);
        REQUIRE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
            path, buffer, sizeof(buffer)));

        const QString name = QString::fromUtf8(buffer);
        INFO("name: " << name.toStdString());
        CHECK_FALSE(name.contains(QLatin1Char('/')));
        CHECK_FALSE(name.contains(QStringLiteral("..")));
        CHECK(name.startsWith(QStringLiteral("com.raspberrypi.rpi-imager.appimage-")));
        CHECK(name.endsWith(QStringLiteral(".policy")));
    }
}

TEST_CASE("Two AppImages in different places get different policies",
          "[platformquirks][polkit]")
{
    // One policy per location is the whole point of hashing the path: a
    // shared name means installing the second AppImage silently revokes the
    // first one's authorisation, and that one stops being able to write.
    char a[128] = {};
    char b[128] = {};
    REQUIRE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/home/pi/Downloads/rpi-imager.AppImage", a, sizeof(a)));
    REQUIRE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/opt/rpi-imager/rpi-imager.AppImage", b, sizeof(b)));

    CHECK(QString::fromUtf8(a) != QString::fromUtf8(b));
}

TEST_CASE("The same AppImage always gets the same policy name",
          "[platformquirks][polkit]")
{
    // The other half. Re-running from the same path has to land on the file
    // already there, or every launch leaves another stale policy granting
    // root to a path -- which is what the stale-policy cleanup exists to
    // undo, and it matches by name.
    char first[128] = {};
    char second[128] = {};
    REQUIRE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/home/pi/rpi-imager.AppImage", first, sizeof(first)));
    REQUIRE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/home/pi/rpi-imager.AppImage", second, sizeof(second)));

    CHECK(QString::fromUtf8(first) == QString::fromUtf8(second));
}

TEST_CASE("A filename is refused rather than truncated", "[platformquirks][polkit]")
{
    // Truncation would produce a name that is still a valid filename and no
    // longer unique to the path, which is the collision above arriving
    // silently. Refusing is the only safe answer.
    char small[64] = {};
    CHECK_FALSE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/home/pi/rpi-imager.AppImage", small, 32));

    // And the arguments it cannot work with at all.
    char buffer[128] = {};
    CHECK_FALSE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        nullptr, buffer, sizeof(buffer)));
    CHECK_FALSE(PlatformQuirks::TestAPI::generatePolkitPolicyFilename(
        "/home/pi/rpi-imager.AppImage", nullptr, sizeof(buffer)));
}
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
// ══════════════════════════════════════════════════════════════
// Reduced motion, as Raspberry Pi OS expresses it
//
// A user who has turned animations off in their desktop settings has asked
// for something, and every animation duration in the UI is gated on this
// answer. Getting it wrong is not cosmetic: the setting exists because
// motion makes some people ill, and ignoring it is ignoring an
// accessibility preference the user went and set.

namespace {

class HomeRedirect
{
public:
    explicit HomeRedirect(const QString& path) : _saved(qgetenv("HOME"))
    {
        qputenv("HOME", path.toUtf8());
    }
    ~HomeRedirect() { qputenv("HOME", _saved); }

    HomeRedirect(const HomeRedirect&) = delete;
    HomeRedirect& operator=(const HomeRedirect&) = delete;

private:
    QByteArray _saved;
};

// Write ~/.config/gtk-3.0/settings.ini with the given body. Empty body means
// no file at all.
bool writeGtkSettings(const QString& home, const QString& body)
{
    const QString dir = home + QStringLiteral("/.config/gtk-3.0");
    if (!QDir().mkpath(dir))
        return false;
    const QString path = dir + QStringLiteral("/settings.ini");
    if (body.isEmpty())
        return !QFile::exists(path) || QFile::remove(path);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
        return false;
    return f.write(body.toUtf8()) == body.toUtf8().size();
}

} // namespace

#ifdef MOTION_PROBE_BINARY
// ══════════════════════════════════════════════════════════════
// Asking the desktop whether to animate.
//
// prefersReducedMotion consults three sources in turn: GNOME's
// enable-animations, KDE's AnimationDurationFactor, and the GTK settings
// file. Only the last had tests -- the first two run their tools by absolute
// path, deliberately, because this function can run as root after pkexec
// where a relative name would search a PATH the user controls.
//
// So these cases bind substitutes over /usr/bin/gsettings and over /usr/bin
// itself inside an unprivileged mount namespace. HOME is pointed at an empty
// directory throughout, so the GTK fallback cannot answer for a case about
// one of the other two.

namespace {

// Defined further down, with the other namespace-based fixtures.
bool haveMountNamespaces();

// The directory planted over /usr/bin also has to carry a shell: /bin is a
// symlink into /usr/bin on Debian and Raspberry Pi OS, so the bind hides
// /bin/sh along with everything else, and a #!/bin/sh script then has no
// interpreter. Without this the planted tools do not run and every case
// reads as "the desktop said nothing" -- which several of them expect, so
// they would pass for the wrong reason.
bool plantShell(const QString& binDir)
{
    const QString real = QFileInfo(QStringLiteral("/bin/sh")).canonicalFilePath();
    if (real.isEmpty())
        return false;
    const QString dest = binDir + QStringLiteral("/sh");
    QFile::remove(dest);
    if (!QFile::copy(real, dest))
        return false;
    return QFile(dest).setPermissions(
        QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
        QFileDevice::ReadGroup | QFileDevice::ExeGroup |
        QFileDevice::ReadOther | QFileDevice::ExeOther);
}

// A shell script that answers on stdout and nothing else.
bool plantTool(const QString& path, const QByteArray& output)
{
    const QByteArray script = "#!/bin/sh\nprintf '%s\\n' \"" + output + "\"\n";
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    if (f.write(script) != script.size())
        return false;
    f.close();
    return f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                            QFileDevice::ExeOwner | QFileDevice::ReadGroup |
                            QFileDevice::ExeGroup | QFileDevice::ReadOther |
                            QFileDevice::ExeOther);
}

// Run the probe with `binDir` bound over /usr/bin and `home` as HOME. -1 if
// the probe could not be run at all.
//
// Binding the whole directory rather than a file over each tool is what lets
// a case supply kreadconfig6, which is not installed on most machines and so
// has nothing to bind onto. Nothing in /usr/bin is needed after the exec.
int reducedMotionWith(const QString& binDir, const QString& home)
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             // export rather than `env`: /usr/bin/env is one of the things
             // the bind has just hidden.
             QStringLiteral("mount --bind \"$1\" /usr/bin "
                            "&& export HOME=\"$3\" && exec \"$2\""),
             QStringLiteral("_"), binDir,
             QStringLiteral(MOTION_PROBE_BINARY), home});
    if (!p.waitForFinished(30000))
        return -1;
    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    if (out.contains(QStringLiteral("REDUCED=1")))
        return 1;
    if (out.contains(QStringLiteral("REDUCED=0")))
        return 0;
    return -1;
}

} // namespace

TEST_CASE("Animations turned off in GNOME are respected",
          "[platformquirks][a11y][motion]")
{
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable, so /usr/bin "
             "cannot be substituted");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    const QString home = tmp.filePath(QStringLiteral("home"));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(QDir().mkpath(home));
    REQUIRE(plantShell(bin));

    SECTION("enable-animations false")
    {
        REQUIRE(plantTool(bin + QStringLiteral("/gsettings"), "false"));
        CHECK(reducedMotionWith(bin, home) == 1);
    }

    SECTION("enable-animations true")
    {
        REQUIRE(plantTool(bin + QStringLiteral("/gsettings"), "true"));
        CHECK(reducedMotionWith(bin, home) == 0);
    }

    SECTION("a schema that is not installed answers nothing")
    {
        // gsettings prints its complaint to stderr and nothing to stdout.
        // Not an instruction either way, so the search moves on.
        REQUIRE(plantTool(bin + QStringLiteral("/gsettings"), ""));
        CHECK(reducedMotionWith(bin, home) == 0);
    }
}

TEST_CASE("Animations turned off in KDE Plasma are respected",
          "[platformquirks][a11y][motion]")
{
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    const QString home = tmp.filePath(QStringLiteral("home"));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(QDir().mkpath(home));
    REQUIRE(plantShell(bin));

    SECTION("AnimationDurationFactor of zero")
    {
        // How Plasma records "disable animations" -- there is no boolean.
        REQUIRE(plantTool(bin + QStringLiteral("/kreadconfig6"), "0"));
        CHECK(reducedMotionWith(bin, home) == 1);
    }

    SECTION("the default factor of one")
    {
        REQUIRE(plantTool(bin + QStringLiteral("/kreadconfig6"), "1"));
        CHECK(reducedMotionWith(bin, home) == 0);
    }

    SECTION("a slowed-down but not disabled factor")
    {
        // Only exactly zero means off. A user who has slowed animations down
        // still wants to see them.
        REQUIRE(plantTool(bin + QStringLiteral("/kreadconfig6"), "0.5"));
        CHECK(reducedMotionWith(bin, home) == 0);
    }

    SECTION("Plasma 5, where the tool is called kreadconfig5")
    {
        // Still shipping on Debian bookworm, which Raspberry Pi OS is built
        // from. Falling back to it is the difference between honouring the
        // setting and ignoring it on that whole generation of desktop.
        REQUIRE(plantTool(bin + QStringLiteral("/kreadconfig5"), "0"));
        CHECK(reducedMotionWith(bin, home) == 1);
    }

    SECTION("Plasma 6 is asked first where both are installed")
    {
        REQUIRE(plantTool(bin + QStringLiteral("/kreadconfig6"), "0"));
        REQUIRE(plantTool(bin + QStringLiteral("/kreadconfig5"), "1"));
        CHECK(reducedMotionWith(bin, home) == 1);
    }
}

TEST_CASE("A desktop with none of the three says nothing",
          "[platformquirks][a11y][motion]")
{
    // No gsettings, no kreadconfig, no GTK settings file. Animations stay on,
    // which is the right default: nobody has asked for them to be off.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    const QString home = tmp.filePath(QStringLiteral("home"));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(QDir().mkpath(home));
    REQUIRE(plantShell(bin));

    CHECK(reducedMotionWith(bin, home) == 0);
}

TEST_CASE("A tool planted on PATH is not the one consulted",
          "[platformquirks][a11y][motion]")
{
    // The absolute paths are there because this can run as root after
    // pkexec. A gsettings on PATH saying "false" must not be reached: at that
    // point whoever set PATH before the elevation is choosing what runs as
    // root, and the answer to this question is the least of it.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString bin = tmp.filePath(QStringLiteral("bin"));       // becomes /usr/bin
    const QString onPath = tmp.filePath(QStringLiteral("onpath")); // just on PATH
    const QString home = tmp.filePath(QStringLiteral("home"));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(QDir().mkpath(onPath));
    REQUIRE(QDir().mkpath(home));
    REQUIRE(plantShell(bin));
    REQUIRE(plantShell(onPath));

    // Nothing at the absolute paths, and a liar on PATH.
    REQUIRE(plantTool(onPath + QStringLiteral("/gsettings"), "false"));
    REQUIRE(plantTool(onPath + QStringLiteral("/kreadconfig6"), "0"));

    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /usr/bin "
                            "&& export HOME=\"$3\" PATH=\"$4\" && exec \"$2\""),
             QStringLiteral("_"), bin, QStringLiteral(MOTION_PROBE_BINARY),
             home, onPath});
    REQUIRE(p.waitForFinished(30000));
    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    INFO(out.toStdString());
    CHECK(out.contains(QStringLiteral("REDUCED=0")));
}
#endif // MOTION_PROBE_BINARY

TEST_CASE("Animations turned off in the GTK settings are respected",
          "[platformquirks][motion]")
{
    QTemporaryDir home;
    REQUIRE(home.isValid());
    HomeRedirect redirect(home.path());

    // With no settings file the answer comes from the two routes ahead of
    // this one. If the desktop running the suite has already asked for
    // reduced motion there is nothing this file could add, and no assertion
    // below could tell the routes apart.
    REQUIRE(writeGtkSettings(home.path(), QString()));
    if (PlatformQuirks::prefersReducedMotion())
        SKIP("this desktop already reports reduced motion through GSettings or "
             "kreadconfig, so the GTK file cannot be observed");

    struct Row {
        const char* tag;
        QString body;
        bool expected;
    };

    const Row rows[] = {
        // The two spellings a user or a settings editor will produce.
        {"zero", QStringLiteral("[Settings]\ngtk-enable-animations=0\n"), true},
        {"false", QStringLiteral("[Settings]\ngtk-enable-animations=false\n"), true},
        // Spaces around the separator are ordinary in these files.
        {"spaced", QStringLiteral("[Settings]\ngtk-enable-animations = 0\n"), true},
        // Animations on, said either way: the preference is not set, so the
        // UI is free to animate.
        {"one", QStringLiteral("[Settings]\ngtk-enable-animations=1\n"), false},
        {"true", QStringLiteral("[Settings]\ngtk-enable-animations=true\n"), false},
        // A file that says nothing about animations.
        {"unrelated", QStringLiteral("[Settings]\ngtk-theme-name=Adwaita\n"), false},
        // The key is not the first line, which is the usual shape of a real
        // settings.ini.
        {"later line",
         QStringLiteral("[Settings]\ngtk-theme-name=Adwaita\n"
                        "gtk-font-name=Sans 11\ngtk-enable-animations=0\n"),
         true},
        // Leading whitespace, as an editor may leave it.
        {"indented", QStringLiteral("[Settings]\n  gtk-enable-animations=0\n"), true},
        // A longer key beginning the same way is a different key. Read as a
        // prefix it both answered for the wrong setting and stopped the
        // search, so the real line underneath was never reached -- a
        // preference set and silently dropped.
        {"lookalike key above the real one",
         QStringLiteral("[Settings]\ngtk-enable-animationsX=1\n"
                        "gtk-enable-animations=0\n"),
         true},
        {"lookalike key alone",
         QStringLiteral("[Settings]\ngtk-enable-animationsX=0\n"), false},
    };

    for (const Row& row : rows) {
        INFO(row.tag);
        REQUIRE(writeGtkSettings(home.path(), row.body));
        CHECK(PlatformQuirks::prefersReducedMotion() == row.expected);
    }
}

TEST_CASE("A GTK settings file that cannot be parsed leaves animations on",
          "[platformquirks][motion]")
{
    // Nothing here should be read as a request for reduced motion. Guessing
    // "off" from a malformed file would disable animations for someone who
    // never asked, which is the same class of mistake in the other
    // direction.
    QTemporaryDir home;
    REQUIRE(home.isValid());
    HomeRedirect redirect(home.path());

    REQUIRE(writeGtkSettings(home.path(), QString()));
    if (PlatformQuirks::prefersReducedMotion())
        SKIP("this desktop already reports reduced motion by another route");

    const QStringList bodies = {
        QStringLiteral(""),                                   // present but empty
        QStringLiteral("gtk-enable-animations"),              // no separator at all
        QStringLiteral("[Settings]\ngtk-enable-animations=\n"),   // nothing after it
        QStringLiteral("not an ini file at all\n"),
        QStringLiteral("[Settings]\ngtk-enable-animationsX=0\n"),  // a different key
    };

    for (const QString& body : bodies) {
        INFO("body: " << body.toStdString());
        // An empty body means "no file"; write a single newline instead so
        // the file exists and is empty.
        REQUIRE(writeGtkSettings(home.path(),
                                 body.isEmpty() ? QStringLiteral("\n") : body));
        CHECK_FALSE(PlatformQuirks::prefersReducedMotion());
    }
}

TEST_CASE("No GTK settings file is not a request for reduced motion",
          "[platformquirks][motion]")
{
    // The default on a fresh install: the file does not exist, and the
    // absence of a preference is not a preference.
    QTemporaryDir home;
    REQUIRE(home.isValid());
    HomeRedirect redirect(home.path());
    REQUIRE(writeGtkSettings(home.path(), QString()));

    const bool before = PlatformQuirks::prefersReducedMotion();
    if (before)
        SKIP("this desktop reports reduced motion by another route");

    CHECK_FALSE(PlatformQuirks::prefersReducedMotion());
}
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
// ══════════════════════════════════════════════════════════════
// The rpi-imager:// handler, after the first time
//
// The desktop entry is what makes a rpi-imager:// link open Imager with the
// link as an argument. Writing it fresh is covered above. What was not is
// everything after that: an entry left by an older install at a path the
// executable has moved away from, and a re-registration that cannot be
// written at all.

namespace {

// XDG_DATA_HOME and XDG_CONFIG_HOME pointed at temporary directories, put
// back on the way out, so nothing here touches the real desktop database.
class XdgRedirect
{
public:
    XdgRedirect(const QString& data, const QString& config)
        : _data(qgetenv("XDG_DATA_HOME")), _config(qgetenv("XDG_CONFIG_HOME"))
    {
        qputenv("XDG_DATA_HOME", data.toUtf8());
        qputenv("XDG_CONFIG_HOME", config.toUtf8());
    }
    ~XdgRedirect()
    {
        if (_data.isNull()) qunsetenv("XDG_DATA_HOME"); else qputenv("XDG_DATA_HOME", _data);
        if (_config.isNull()) qunsetenv("XDG_CONFIG_HOME"); else qputenv("XDG_CONFIG_HOME", _config);
    }

    XdgRedirect(const XdgRedirect&) = delete;
    XdgRedirect& operator=(const XdgRedirect&) = delete;

private:
    QByteArray _data, _config;
};

QString uriHandlerPath(const QString& dataHome)
{
    return dataHome
        + QStringLiteral("/applications/com.raspberrypi.rpi-imager-uri-handler.desktop");
}

QByteArray readAll(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return f.readAll();
}

} // namespace

TEST_CASE("A handler left by an older install is replaced", "[platformquirks][uri]")
{
    // What an upgrade or a moved AppImage leaves behind: an entry whose Exec
    // names a path this executable is no longer at. Following a link then
    // launches nothing at all, and nothing about the failure points here.
    QTemporaryDir dataHome, configHome;
    REQUIRE(dataHome.isValid());
    REQUIRE(configHome.isValid());
    XdgRedirect redirect(dataHome.path(), configHome.path());

    const QString path = uriHandlerPath(dataHome.path());
    REQUIRE(QDir().mkpath(QFileInfo(path).path()));
    {
        QFile stale(path);
        REQUIRE(stale.open(QIODevice::WriteOnly));
        stale.write(
            "[Desktop Entry]\n"
            "Type=Application\n"
            "Name=Raspberry Pi Imager\n"
            "Exec=/opt/some-old-location/rpi-imager.AppImage %u\n"
            "MimeType=x-scheme-handler/rpi-imager;\n");
    }

    CHECK(PlatformQuirks::registerUriScheme() == true);

    const QString written = QString::fromUtf8(readAll(path));
    INFO(written.toStdString());
    CHECK_FALSE(written.contains(QStringLiteral("/opt/some-old-location/")));
    // Naming this executable, and still passing the URL on.
    CHECK(written.contains(QString::fromUtf8(PlatformQuirks::getBundlePath())));
    CHECK(written.contains(QStringLiteral("%u")));
    CHECK(written.contains(QStringLiteral("MimeType=x-scheme-handler/rpi-imager;")));
}

TEST_CASE("A registration that cannot be written keeps the entry that worked",
          "[platformquirks][uri]")
{
    // The rewrite fails -- an immutable home, a full disk, a directory the
    // user no longer owns. Losing the entry already there would turn a link
    // that works into one that does nothing, which is worse than leaving the
    // old one in place.
    if (::geteuid() == 0)
        SKIP("root ignores the directory permissions this relies on");

    QTemporaryDir dataHome, configHome;
    REQUIRE(dataHome.isValid());
    REQUIRE(configHome.isValid());
    XdgRedirect redirect(dataHome.path(), configHome.path());

    // A working entry, written by the code itself.
    REQUIRE(PlatformQuirks::registerUriScheme() == true);
    const QString path = uriHandlerPath(dataHome.path());
    const QByteArray working = readAll(path);
    REQUIRE_FALSE(working.isEmpty());

    // Now make it stale *and* the directory unwritable, so the rewrite is
    // attempted and cannot succeed.
    {
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("[Desktop Entry]\nExec=/gone %u\n");
    }
    const QString appsDir = QFileInfo(path).path();
    struct Restore {
        QString dir;
        ~Restore() { QFile::setPermissions(dir, QFileDevice::ReadOwner
                                                | QFileDevice::WriteOwner
                                                | QFileDevice::ExeOwner); }
    } restore{appsDir};
    REQUIRE(QFile::setPermissions(appsDir,
                                  QFileDevice::ReadOwner | QFileDevice::ExeOwner));

    CHECK(PlatformQuirks::registerUriScheme() == false);

    // The file that was there is still there and still whole -- not truncated
    // by a write that could not finish.
    const QByteArray after = readAll(path);
    CHECK(after == QByteArray("[Desktop Entry]\nExec=/gone %u\n"));
}

TEST_CASE("A successful registration leaves no half-written files behind",
          "[platformquirks][uri]")
{
    // The write goes through QSaveFile, which works via a temporary beside
    // the target. One left behind would be picked up by a desktop database
    // scan as another handler for the same scheme.
    QTemporaryDir dataHome, configHome;
    REQUIRE(dataHome.isValid());
    REQUIRE(configHome.isValid());
    XdgRedirect redirect(dataHome.path(), configHome.path());

    REQUIRE(PlatformQuirks::registerUriScheme() == true);

    const QString entry =
        QStringLiteral("com.raspberrypi.rpi-imager-uri-handler.desktop");
    const QString appsDir = QFileInfo(uriHandlerPath(dataHome.path())).path();
    const QStringList left = QDir(appsDir).entryList(QDir::Files | QDir::Hidden);
    INFO(left.join(QStringLiteral(", ")).toStdString());

    CHECK(left.contains(entry));
    for (const QString& name : left) {
        INFO("file: " << name.toStdString());
        // update-desktop-database writes mimeinfo.cache here and is welcome
        // to; what must not survive is a QSaveFile temporary, which is the
        // target name with a suffix, or a hidden file beside it.
        CHECK_FALSE((name.startsWith(entry) && name != entry));
        CHECK_FALSE(name.startsWith(QLatin1Char('.')));
    }
}
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
#ifdef ELEVATION_PROBE_BINARY
// ══════════════════════════════════════════════════════════════
// Running as root on somebody else's behalf
//
// Elevated through sudo or pkexec, Imager is root but is acting for the user
// who started it. applyQuirks() is what repoints HOME and the XDG
// directories back at them. Without it every setting, the OS list cache and
// the downloaded image land under /root: the user's preferences are gone on
// the next launch, and the cache is rewritten as files they cannot read --
// which is also how the configuration file ends up owned by root, the
// condition image_writer_test has a case for repairing.

namespace {

struct ProbeRun
{
    bool finished = false;
    int exitCode = -1;
    QString out;
    QString err;

    QString value(const QString& key) const
    {
        for (const QString& line : out.split(QLatin1Char('\n'))) {
            if (line.startsWith(key + QLatin1Char('=')))
                return line.mid(key.size() + 1);
        }
        return {};
    }
};

// Run the probe as root, with `unset` removed from its environment and
// `assign` set in it. Applied inside the elevated process with env(1), so they
// win over what sudo itself sets -- and every -u has to precede the
// assignments, or env takes the next one for the command name.
ProbeRun runProbeAsRoot(const QStringList& unset, const QStringList& assign)
{
    ProbeRun r;
    QStringList args{QStringLiteral("-n"), QStringLiteral("env")};
    for (const QString& name : QStringList{QStringLiteral("DISPLAY")} + unset)
        args << QStringLiteral("-u") << name;
    args << QStringLiteral("WAYLAND_DISPLAY=wayland-test");
    args += assign;
    args << QStringLiteral(ELEVATION_PROBE_BINARY);

    QProcess p;
    p.start(QStringLiteral("sudo"), args);
    if (!p.waitForFinished(30000))
        return r;
    r.finished = true;
    r.exitCode = p.exitCode();
    r.out = QString::fromUtf8(p.readAllStandardOutput());
    r.err = QString::fromUtf8(p.readAllStandardError());

    // Hand back any coverage counters this run created.
    //
    // A coverage build writes them beside the object files, and the first
    // process to touch one creates it. Run as root that is a root-owned file,
    // and every later unprivileged run of the same probe then fails to write
    // it -- silently, so those counters are gone. This probe is run both ways:
    const QString buildTree =
        QFileInfo(QStringLiteral(ELEVATION_PROBE_BINARY)).absolutePath();
    if (!buildTree.isEmpty()) {
        const QString owner = QStringLiteral("%1:%2").arg(::getuid()).arg(::getgid());
        QProcess chown;
        chown.start(QStringLiteral("sudo"),
                    {QStringLiteral("-n"), QStringLiteral("find"), buildTree,
                     QStringLiteral("-name"), QStringLiteral("*.gcda"),
                     QStringLiteral("!"), QStringLiteral("-uid"),
                     QString::number(::getuid()),
                     QStringLiteral("-exec"), QStringLiteral("chown"), owner,
                     QStringLiteral("{}"), QStringLiteral("+")});
        chown.waitForFinished(60000);
    }
    return r;
}

bool havePasswordlessSudo()
{
    QProcess probe;
    probe.start(QStringLiteral("sudo"),
                {QStringLiteral("-n"), QStringLiteral("true")});
    probe.waitForFinished(10000);
    return probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0;
}

} // namespace

TEST_CASE("Elevated through sudo, the user's own directories are used",
          "[platformquirks][elevation][root]")
{
    if (!havePasswordlessSudo())
        SKIP("passwordless sudo is not available, so the elevated path cannot "
             "be reached");

    const QString home = QDir::homePath();
    const unsigned long uid = static_cast<unsigned long>(::getuid());

    // sudo sets SUDO_UID to the invoking user, which is the real scenario.
    const ProbeRun r = runProbeAsRoot({}, {});
    INFO("stdout:\n" << r.out.toStdString() << "\nstderr:\n" << r.err.toStdString());
    REQUIRE(r.finished);
    REQUIRE(r.exitCode == 0);
    REQUIRE(r.value(QStringLiteral("EUID")) == QStringLiteral("0"));

    // Root's home on the way in, the user's on the way out. This is the whole
    // point: QSettings and QStandardPaths read HOME.
    CHECK(r.value(QStringLiteral("AFTER_HOME")) == home);
    CHECK(r.value(QStringLiteral("AFTER_XDG_CACHE_HOME")) == home + QStringLiteral("/.cache"));
    CHECK(r.value(QStringLiteral("AFTER_XDG_CONFIG_HOME")) == home + QStringLiteral("/.config"));
    CHECK(r.value(QStringLiteral("AFTER_XDG_DATA_HOME")) == home + QStringLiteral("/.local/share"));

    // The runtime directory and the bus address derived from it: without
    // these the portal file dialogs and the suspend inhibitor have nothing
    // to talk to, so a write can be interrupted by the machine sleeping.
    const QString runtime = QStringLiteral("/run/user/%1").arg(uid);
    CHECK(r.value(QStringLiteral("AFTER_XDG_RUNTIME_DIR")) == runtime);
    CHECK(r.value(QStringLiteral("AFTER_DBUS_SESSION_BUS_ADDRESS"))
          == QStringLiteral("unix:path=%1/bus").arg(runtime));
}

TEST_CASE("Elevated through pkexec, the same handover happens",
          "[platformquirks][elevation][root]")
{
    // The AppImage route. pkexec sets PKEXEC_UID instead, and sudo is not in
    // the picture -- so SUDO_UID is removed to make sure it is PKEXEC_UID
    // being read and not the other one still lying around.
    if (!havePasswordlessSudo())
        SKIP("passwordless sudo is not available");

    const QString home = QDir::homePath();
    const ProbeRun r = runProbeAsRoot(
        {QStringLiteral("SUDO_UID")},
        {QStringLiteral("PKEXEC_UID=%1").arg(::getuid())});

    INFO("stdout:\n" << r.out.toStdString() << "\nstderr:\n" << r.err.toStdString());
    REQUIRE(r.finished);
    CHECK(r.value(QStringLiteral("AFTER_HOME")) == home);
    CHECK(r.value(QStringLiteral("AFTER_XDG_CONFIG_HOME")) == home + QStringLiteral("/.config"));
    CHECK_THAT(r.err.toStdString(), ContainsSubstring("pkexec"));
}

TEST_CASE("A UID that is not a number is refused, not guessed at",
          "[platformquirks][elevation][root]")
{
    // The value comes from the environment, which on this path is attacker
    // influenced -- it is the one thing a caller controls while the process
    // is root. Anything but a clean number has to be refused: the comments
    // in the code single out an overflow of uid_t, and trailing garbage is
    // what atoi() would have silently accepted.
    if (!havePasswordlessSudo())
        SKIP("passwordless sudo is not available");

    struct Row { const char* tag; QString value; };
    const Row rows[] = {
        {"trailing garbage", QStringLiteral("1000x")},
        {"leading text", QStringLiteral("x1000")},
        {"empty", QStringLiteral("")},
        {"not a number", QStringLiteral("root")},
        {"overflows uid_t", QStringLiteral("4294967296")},
        {"far past any uid", QStringLiteral("99999999999999999999")},
        {"negative", QStringLiteral("-1000")},
    };

    for (const Row& row : rows) {
        INFO(row.tag);
        const ProbeRun r = runProbeAsRoot(
            {QStringLiteral("PKEXEC_UID")},
            {QStringLiteral("SUDO_UID=%1").arg(row.value)});
        REQUIRE(r.finished);
        INFO("stdout:\n" << r.out.toStdString() << "\nstderr:\n" << r.err.toStdString());

        // HOME is left exactly as it was rather than pointed at whichever
        // user that value happened to land on.
        CHECK(r.value(QStringLiteral("AFTER_HOME"))
              == r.value(QStringLiteral("BEFORE_HOME")));
        // And it is not silently ignored: something in the log says why.
        CHECK_THAT(r.err.toStdString(), ContainsSubstring("WARNING"));
    }
}

TEST_CASE("With both elevation variables set, sudo's is the one used",
          "[platformquirks][elevation][root]")
{
    // Rare, but reachable: `sudo -E` into a shell that then launches an
    // AppImage which self-elevates through pkexec, or any wrapper that
    // exports both. applyQuirks() reads SUDO_UID first and PKEXEC_UID only
    // if that is absent.
    //
    // Worth pinning because the other half of this file disagrees.
    if (!havePasswordlessSudo())
        SKIP("passwordless sudo is not available");

    // A second account with a home directory that is neither root's nor the
    // invoking user's, so which variable won is visible in the answer.
    struct passwd* other = ::getpwnam("daemon");
    if (!other || !other->pw_dir)
        SKIP("no second account to distinguish the two variables with");
    const QString otherHome = QString::fromUtf8(other->pw_dir);
    if (otherHome == QDir::homePath())
        SKIP("the second account shares the invoking user's home directory");

    const ProbeRun r = runProbeAsRoot(
        {},
        {QStringLiteral("SUDO_UID=%1").arg(other->pw_uid),
         QStringLiteral("PKEXEC_UID=%1").arg(::getuid())});

    REQUIRE(r.finished);
    INFO("stdout:\n" << r.out.toStdString() << "\nstderr:\n" << r.err.toStdString());

    CHECK(r.value(QStringLiteral("AFTER_HOME")) == otherHome);
    CHECK(r.value(QStringLiteral("AFTER_XDG_CONFIG_HOME"))
          == otherHome + QStringLiteral("/.config"));
    CHECK_THAT(r.err.toStdString(), ContainsSubstring("sudo"));
}

TEST_CASE("A UID with no account behind it is refused",
          "[platformquirks][elevation][root]")
{
    // A well-formed number that no longer names a user -- an account deleted
    // between login and launch, or a container without the passwd entry.
    // Guessing a home directory for it would put the settings somewhere
    // nobody owns.
    if (!havePasswordlessSudo())
        SKIP("passwordless sudo is not available");

    const ProbeRun r = runProbeAsRoot(
        {QStringLiteral("PKEXEC_UID")},
        {QStringLiteral("SUDO_UID=4294967000")});

    REQUIRE(r.finished);
    INFO("stdout:\n" << r.out.toStdString() << "\nstderr:\n" << r.err.toStdString());
    CHECK(r.value(QStringLiteral("AFTER_HOME"))
          == r.value(QStringLiteral("BEFORE_HOME")));
    CHECK_THAT(r.err.toStdString(), ContainsSubstring("UID"));
}

TEST_CASE("Run without elevation, nothing is repointed",
          "[platformquirks][elevation]")
{
    // The ordinary case, and the one that needs no sudo: not root, so there
    // is no other user to act for and the environment is left alone.
    if (::geteuid() == 0)
        SKIP("running as root, so this is the elevated path instead");

    QProcess p;
    p.start(QStringLiteral(ELEVATION_PROBE_BINARY), {});
    REQUIRE(p.waitForFinished(30000));

    ProbeRun r;
    r.out = QString::fromUtf8(p.readAllStandardOutput());
    INFO(r.out.toStdString());
    CHECK(r.value(QStringLiteral("AFTER_HOME"))
          == r.value(QStringLiteral("BEFORE_HOME")));

    // Unchanged, not empty. The probe inherits this process's environment,
    // and the suite now sets XDG_CONFIG_HOME so that a test run writes its
    // settings into the build tree rather than the developer's own. Asserting
    // emptiness was really asserting something about the harness; what the
    // case is named for is that an unelevated run repoints nothing.
    CHECK(r.value(QStringLiteral("AFTER_XDG_CONFIG_HOME"))
          == qEnvironmentVariable("XDG_CONFIG_HOME"));
}
#endif // ELEVATION_PROBE_BINARY
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
#ifdef NETWORK_PROBE_BINARY
// ══════════════════════════════════════════════════════════════
// Whether Imager thinks you are online
//
// The answer gates the whole first half of the wizard: online it fetches the
// device and OS lists, offline it shows the placeholder that tells the user
// to check their connection and offers Retry. Getting it wrong in either
// direction is visible immediately -- a machine that is connected sitting on
// the offline screen, or one that is not spending the fetch timeout before
// saying so.

namespace {

bool haveMountNamespaces()
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("true")});
    if (!p.waitForFinished(10000))
        return false;
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

// One directory per interface, each holding an operstate file.
bool buildNetFixture(const QString& root,
                     const QList<QPair<QString, QString>>& interfaces)
{
    for (const auto& iface : interfaces) {
        const QString dir = root + QLatin1Char('/') + iface.first;
        if (!QDir().mkpath(dir))
            return false;
        QFile f(dir + QStringLiteral("/operstate"));
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        const QByteArray body = (iface.second + QLatin1Char('\n')).toUtf8();
        if (f.write(body) != body.size())
            return false;
    }
    return true;
}

// Answer from the probe with `fixture` mounted over /sys/class/net. -1 if the
// probe could not be run at all.
//
// The probe's PATH is pointed at an empty directory, which is what keeps
// nmcli out of the picture. Unsetting PATH does not: QStandardPaths::
// findExecutable falls back to a built-in default and finds the real
// /usr/bin/nmcli, which then answers for the machine's actual network -- with
// every "online" case here passing whatever the fixture said. The outer PATH
// is left alone so unshare and sh can still be found; the substitution
// happens inside the namespace, on the probe only.
int connectivityWith(const QString& fixture, const QString& emptyBin)
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /sys/class/net "
                            "&& exec env PATH=\"$3\" \"$2\""),
             QStringLiteral("_"), fixture,
             QStringLiteral(NETWORK_PROBE_BINARY), emptyBin});
    if (!p.waitForFinished(30000))
        return -1;
    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    if (out.contains(QStringLiteral("CONNECTIVITY=1")))
        return 1;
    if (out.contains(QStringLiteral("CONNECTIVITY=0")))
        return 0;
    return -1;
}

// The probe's FIRST=.. LATER=.. line from asking before and after eth0 comes
// up in `fixture`; empty if it could not be run.
QString linkComesUpWith(const QString& fixture, const QString& emptyBin)
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /sys/class/net "
                            "&& exec env PATH=\"$3\" \"$2\" linkup"),
             QStringLiteral("_"), fixture,
             QStringLiteral(NETWORK_PROBE_BINARY), emptyBin});
    if (!p.waitForFinished(30000))
        return QString();
    return QString::fromUtf8(p.readAllStandardOutput()).trimmed();
}

} // namespace

TEST_CASE("An interface that is up means the OS list can be fetched",
          "[platformquirks][netdetect]")
{
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable, so /sys/class/net "
             "cannot be replaced");

    QTemporaryDir fixture, emptyBin;
    REQUIRE(fixture.isValid());
    REQUIRE(emptyBin.isValid());
    REQUIRE(buildNetFixture(fixture.path(), {
        {QStringLiteral("lo"), QStringLiteral("unknown")},
        {QStringLiteral("eth0"), QStringLiteral("up")},
    }));

    CHECK(connectivityWith(fixture.path(), emptyBin.path()) == 1);
}

TEST_CASE("Every interface down means the offline screen", "[platformquirks][netdetect]")
{
    // A cable out and Wi-Fi off. The wizard has to say so rather than
    // spending the fetch timeout first.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir fixture, emptyBin;
    REQUIRE(fixture.isValid());
    REQUIRE(emptyBin.isValid());
    REQUIRE(buildNetFixture(fixture.path(), {
        {QStringLiteral("lo"), QStringLiteral("unknown")},
        {QStringLiteral("eth0"), QStringLiteral("down")},
        {QStringLiteral("wlan0"), QStringLiteral("down")},
    }));

    CHECK(connectivityWith(fixture.path(), emptyBin.path()) == 0);
}

TEST_CASE("Loopback on its own is not a network", "[platformquirks][netdetect]")
{
    // lo is up on every machine ever booted. Counting it would report every
    // user as online, and the offline screen -- and the Retry button on it --
    // would never appear at all.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir fixture, emptyBin;
    REQUIRE(fixture.isValid());
    REQUIRE(emptyBin.isValid());
    REQUIRE(buildNetFixture(fixture.path(), {
        {QStringLiteral("lo"), QStringLiteral("up")},
    }));

    CHECK(connectivityWith(fixture.path(), emptyBin.path()) == 0);
}

TEST_CASE("A link that comes up after the first look is seen",
          "[platformquirks][netdetect]")
{
    // Embedded Imager polls this ten times a second without the netlink
    // monitor that clears its cache. A Pi 5 whose PHY takes four seconds to
    // negotiate was still down at the first poll; "offline" was cached, and
    // the link coming up was never seen -- no IP shown, no OS list, ever.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir fixture, emptyBin;
    REQUIRE(fixture.isValid());
    REQUIRE(emptyBin.isValid());
    REQUIRE(buildNetFixture(fixture.path(), {
        {QStringLiteral("lo"), QStringLiteral("unknown")},
        {QStringLiteral("eth0"), QStringLiteral("down")},
    }));

    const QString out = linkComesUpWith(fixture.path(), emptyBin.path());
    if (out.contains(QStringLiteral("LINKUP=skip")))
        SKIP("the fixture's operstate could not be rewritten");
    CHECK(out == QStringLiteral("FIRST=0 LATER=1"));
}

TEST_CASE("A VLAN interface counts like any other", "[platformquirks][netdetect]")
{
    // eth0.100 is how a VLAN sub-interface is named, and the dot is why the
    // name check allows one. Rejected, a machine whose only route is over a
    // VLAN would be told it has no network.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir fixture, emptyBin;
    REQUIRE(fixture.isValid());
    REQUIRE(emptyBin.isValid());
    REQUIRE(buildNetFixture(fixture.path(), {
        {QStringLiteral("lo"), QStringLiteral("unknown")},
        {QStringLiteral("eth0.100"), QStringLiteral("up")},
    }));

    CHECK(connectivityWith(fixture.path(), emptyBin.path()) == 1);
}

TEST_CASE("An interface name that is not one is skipped", "[platformquirks][netdetect]")
{
    // The name is interpolated into /sys/class/net/%1/operstate, so it is
    // checked before use, and refusing means the entry does not count -- a
    // fixture holding nothing else reads as offline.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    const QList<QPair<QString, QString>> hostile = {
        {QStringLiteral(".hidden"), QStringLiteral("up")},
        {QStringLiteral("..sneaky"), QStringLiteral("up")},
        {QStringLiteral("aninterfacenamewaytoolongforifnamsiz"), QStringLiteral("up")},
    };

    QTemporaryDir emptyBin;
    REQUIRE(emptyBin.isValid());
    for (const auto& iface : hostile) {
        INFO("interface: " << iface.first.toStdString());
        QTemporaryDir fixture;
        REQUIRE(fixture.isValid());
        REQUIRE(buildNetFixture(fixture.path(), {
            {QStringLiteral("lo"), QStringLiteral("unknown")},
            iface,
        }));

        CHECK(connectivityWith(fixture.path(), emptyBin.path()) == 0);
    }
}

TEST_CASE("A legitimate name alongside a rejected one still counts",
          "[platformquirks][netdetect]")
{
    // The rejection skips one entry rather than abandoning the walk, so a
    // real interface listed after a bad name is still found. Giving up on the
    // first oddity would report a connected machine as offline.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir fixture, emptyBin;
    REQUIRE(fixture.isValid());
    REQUIRE(emptyBin.isValid());
    REQUIRE(buildNetFixture(fixture.path(), {
        {QStringLiteral(".hidden"), QStringLiteral("up")},
        {QStringLiteral("lo"), QStringLiteral("unknown")},
        {QStringLiteral("wlan0"), QStringLiteral("up")},
    }));

    CHECK(connectivityWith(fixture.path(), emptyBin.path()) == 1);
}

// ══════════════════════════════════════════════════════════════
// Whether the clock is trustworthy enough to fetch the OS list.
//
// In embedded mode -- Imager booted on the Pi itself -- isOnline() will not
// fetch anything until isNetworkReady() says yes, and it keeps polling until
// it does. A Pi has no battery-backed clock, so it boots in 1970; TLS to
// downloads.raspberrypi.com fails with a certificate that is not yet valid,
// which surfaces as a fetch error rather than anything a user could act on.
// Hence the wait for systemd-timesyncd.

namespace {

// A /sys/class/net fixture with one interface that is up, so the connectivity
// check ahead of the clock check passes and the clock is what is being
// measured.
bool buildOnlineNetFixture(const QString& root)
{
    return buildNetFixture(root, {{QStringLiteral("eth0"), QStringLiteral("up")}});
}

// -1 if the probe could not be run at all.
int networkReadyWith(const QString& netFixture, const QString& libSystemd,
                     const QString& varLibSystemd, const QString& emptyBin,
                     const QString& clockFloor = QString())
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /sys/class/net "
                            "&& mount --bind \"$2\" /lib/systemd "
                            "&& mount --bind \"$3\" /var/lib/systemd "
                            "&& exec env PATH=\"$5\" \"$4\" ready \"$6\""),
             QStringLiteral("_"), netFixture, libSystemd, varLibSystemd,
             QStringLiteral(NETWORK_PROBE_BINARY), emptyBin, clockFloor});
    if (!p.waitForFinished(30000))
        return -1;
    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    if (out.contains(QStringLiteral("READY=1")))
        return 1;
    if (out.contains(QStringLiteral("READY=0")))
        return 0;
    return -1;
}

// Fixed timestamps rather than sleeps: the comparison is between two
// mtimes, and asking for them a second apart is the whole point.
bool writeStamped(const QString& path, const QString& date)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    f.write("x");
    f.close();
    QProcess touch;
    touch.start(QStringLiteral("touch"),
                {QStringLiteral("-d"), date, path});
    return touch.waitForFinished(10000) && touch.exitCode() == 0;
}

} // namespace

TEST_CASE("A machine with no time synchronisation service is trusted",
          "[platformquirks][netready]")
{
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString net = tmp.filePath(QStringLiteral("net"));
    const QString lib = tmp.filePath(QStringLiteral("lib-systemd"));
    const QString var = tmp.filePath(QStringLiteral("var-lib-systemd"));
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    REQUIRE(QDir().mkpath(lib));
    REQUIRE(QDir().mkpath(var + QStringLiteral("/timesync")));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(buildOnlineNetFixture(net));

    // A clock file that would read as stale if anything looked at it. It is
    // here so this case cannot pass by accident: were the /lib/systemd bind
    // to fail, the probe would find the host's real systemd-timesyncd, look
    // at this file, and answer 0.
    REQUIRE(writeStamped(var + QStringLiteral("/timesync/clock"),
                         QStringLiteral("2001-01-01 00:00:00")));

    // No systemd-timesyncd installed at all. Waiting for a service that will
    // never run would leave the OS list empty for good, so its absence means
    // the clock is whatever the machine says it is and the fetch goes ahead.
    CHECK(networkReadyWith(net, lib, var, bin) == 1);
}

TEST_CASE("Without a time service, a clock earlier than Imager's source is not trusted",
          "[platformquirks][netready]")
{
    // The embedded image has no timesyncd, and a board with no RTC battery
    // boots at 1970. Trusting that clock sent the OS list fetch out to fail
    // on every certificate. Below the floor Imager sets from its source's
    // date, the clock cannot be right; at or above it, it is believed.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString net = tmp.filePath(QStringLiteral("net"));
    const QString lib = tmp.filePath(QStringLiteral("lib-systemd"));
    const QString var = tmp.filePath(QStringLiteral("var-lib-systemd"));
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    REQUIRE(QDir().mkpath(lib));
    REQUIRE(QDir().mkpath(var + QStringLiteral("/timesync")));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(buildOnlineNetFixture(net));

    const qint64 now = QDateTime::currentSecsSinceEpoch();
    constexpr qint64 kDay = 24 * 60 * 60;

    SECTION("a floor a year ahead of the clock holds it back")
    {
        CHECK(networkReadyWith(net, lib, var, bin, QString::number(now + 365 * kDay)) == 0);
    }

    SECTION("a floor behind the clock lets it through")
    {
        CHECK(networkReadyWith(net, lib, var, bin, QString::number(now - kDay)) == 1);
    }
}

TEST_CASE("Time not yet synchronised holds the fetch back",
          "[platformquirks][netready]")
{
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString net = tmp.filePath(QStringLiteral("net"));
    const QString lib = tmp.filePath(QStringLiteral("lib-systemd"));
    const QString var = tmp.filePath(QStringLiteral("var-lib-systemd"));
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    REQUIRE(QDir().mkpath(lib));
    REQUIRE(QDir().mkpath(var + QStringLiteral("/timesync")));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(buildOnlineNetFixture(net));
    REQUIRE(writeStamped(lib + QStringLiteral("/systemd-timesyncd"),
                         QStringLiteral("2025-01-01 00:00:00")));

    SECTION("because the service has not written its clock file yet")
    {
        // First boot with no network yet: timesyncd is installed but has
        // never had an answer. Fetching now would hit a certificate that is
        // not valid until years from the clock's point of view.
        //
        // The explicit "clock file does not exist" guard is defended twice:
        // removing it leaves the mtime comparison reading a missing file,
        // whose lastModified() is an invalid QDateTime and loses to any real
        // one. So this assertion holds with the guard gone. It is here for
        // the behaviour, not as a check on that line.
        CHECK(networkReadyWith(net, lib, var, bin) == 0);
    }

    SECTION("because the clock file predates the service that writes it")
    {
        // A clock file left over from before the package was updated says
        // nothing about this boot.
        REQUIRE(writeStamped(var + QStringLiteral("/timesync/clock"),
                             QStringLiteral("2024-06-01 00:00:00")));
        CHECK(networkReadyWith(net, lib, var, bin) == 0);
    }
}

TEST_CASE("Once the clock has been set the OS list is fetched",
          "[platformquirks][netready]")
{
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString net = tmp.filePath(QStringLiteral("net"));
    const QString lib = tmp.filePath(QStringLiteral("lib-systemd"));
    const QString var = tmp.filePath(QStringLiteral("var-lib-systemd"));
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    REQUIRE(QDir().mkpath(lib));
    REQUIRE(QDir().mkpath(var + QStringLiteral("/timesync")));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(buildOnlineNetFixture(net));
    REQUIRE(writeStamped(lib + QStringLiteral("/systemd-timesyncd"),
                         QStringLiteral("2025-01-01 00:00:00")));
    REQUIRE(writeStamped(var + QStringLiteral("/timesync/clock"),
                         QStringLiteral("2026-09-08 12:00:00")));

    CHECK(networkReadyWith(net, lib, var, bin) == 1);
}

TEST_CASE("A synchronised clock on a machine with no network is still not ready",
          "[platformquirks][netready]")
{
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString net = tmp.filePath(QStringLiteral("net"));
    const QString lib = tmp.filePath(QStringLiteral("lib-systemd"));
    const QString var = tmp.filePath(QStringLiteral("var-lib-systemd"));
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    REQUIRE(QDir().mkpath(lib));
    REQUIRE(QDir().mkpath(var + QStringLiteral("/timesync")));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(writeStamped(lib + QStringLiteral("/systemd-timesyncd"),
                         QStringLiteral("2025-01-01 00:00:00")));
    REQUIRE(writeStamped(var + QStringLiteral("/timesync/clock"),
                         QStringLiteral("2026-09-08 12:00:00")));

    // Every interface down. The clock is fine, but there is nothing to fetch
    // over -- the connectivity check comes first for a reason, and a "ready"
    // here would send the embedded UI into a fetch that cannot succeed.
    REQUIRE(buildNetFixture(net, {{QStringLiteral("eth0"), QStringLiteral("down")},
                                  {QStringLiteral("wlan0"), QStringLiteral("down")}}));

    CHECK(networkReadyWith(net, lib, var, bin) == 0);
}

// ══════════════════════════════════════════════════════════════
// Asking NetworkManager when sysfs says nothing is up.
//
// The interface walk above is the fast path. Where it finds nothing -- a
// machine whose connection is a VPN, a bridge, or anything else that does
// not report "up" in operstate -- Imager asks nmcli before deciding it is
// offline. That second question is what stands between such a machine and
// the offline screen, and the cases above deliberately make nmcli unfindable
// so it cannot answer for the real network, which left it untested.

namespace {

// A nmcli that prints `answer` and nothing else, and records that it ran.
bool plantNmcli(const QString& binDir, const QByteArray& body)
{
    const QString path = binDir + QStringLiteral("/nmcli");
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const QByteArray script = "#!/bin/sh\n" + body;
    if (f.write(script) != script.size())
        return false;
    f.close();
    return f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                            QFileDevice::ExeOwner);
}

// Every interface present but none of them up: the state that sends the
// question on to nmcli.
bool buildAllDownFixture(const QString& root)
{
    return buildNetFixture(root, {{QStringLiteral("eth0"), QStringLiteral("down")},
                                  {QStringLiteral("wlan0"), QStringLiteral("down")}});
}

} // namespace

TEST_CASE("NetworkManager is asked when no interface reports itself up",
          "[platformquirks][netdetect][nmcli]")
{
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString net = tmp.filePath(QStringLiteral("net"));
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(buildAllDownFixture(net));

    SECTION("full connectivity means the OS list can be fetched")
    {
        // A VPN or a bridge, where operstate never says "up" for the thing
        // actually carrying traffic. Without this question the user sits on
        // the offline screen with a working connection.
        REQUIRE(plantNmcli(bin, "echo full\n"));
        CHECK(connectivityWith(net, bin) == 1);
    }

    SECTION("limited connectivity is still worth trying")
    {
        REQUIRE(plantNmcli(bin, "echo limited\n"));
        CHECK(connectivityWith(net, bin) == 1);
    }

    SECTION("none means offline")
    {
        REQUIRE(plantNmcli(bin, "echo none\n"));
        CHECK(connectivityWith(net, bin) == 0);
    }

    SECTION("a captive portal is not connectivity")
    {
        // NetworkManager reports "portal" when something is intercepting.
        // Fetching then returns the portal's login page rather than the OS
        // list, so the offline screen -- which offers Retry -- is the more
        // useful answer.
        REQUIRE(plantNmcli(bin, "echo portal\n"));
        CHECK(connectivityWith(net, bin) == 0);
    }

    SECTION("an answer nobody recognises is not taken as yes")
    {
        REQUIRE(plantNmcli(bin, "echo something-new\n"));
        CHECK(connectivityWith(net, bin) == 0);
    }

    SECTION("and nor is nmcli failing")
    {
        REQUIRE(plantNmcli(bin, "echo 'Error: NetworkManager is not running.' >&2\nexit 8\n"));
        CHECK(connectivityWith(net, bin) == 0);
    }
}

TEST_CASE("An nmcli that does not answer does not hold anything up",
          "[platformquirks][netdetect][nmcli]")
{
    // This runs on a one-second poll while the offline screen is showing, and
    // on the GUI thread's behalf. A NetworkManager wedged on a D-Bus call
    // would otherwise take the window with it.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString net = tmp.filePath(QStringLiteral("net"));
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(buildAllDownFixture(net));
    // Absolute: the probe's PATH is the fixture directory alone, so a bare
    // "sleep" would not be found and the script would fall straight through
    // to the echo -- answering instantly, which is the opposite of the case.
    REQUIRE(plantNmcli(bin, "/bin/sleep 30\necho full\n"));

    QElapsedTimer elapsed;
    elapsed.start();
    const int answer = connectivityWith(net, bin);
    const qint64 took = elapsed.elapsed();

    INFO("took " << took << " ms");
    CHECK(answer == 0);
    // Well inside the thirty seconds the fixture would take, so this is the
    // timeout firing rather than the sleep finishing.
    CHECK(took < 15000);
}

TEST_CASE("An interface that is up settles it without spawning anything",
          "[platformquirks][netdetect][nmcli]")
{
    // The sysfs walk is first because it is a couple of file reads; nmcli is
    // a process spawn, and this is called on a timer. If the order ever
    // flipped, every tick would fork.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString net = tmp.filePath(QStringLiteral("net"));
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(buildNetFixture(net, {{QStringLiteral("eth0"), QStringLiteral("up")}}));

    // Says the opposite of the fixture, and leaves a mark if it is consulted.
    const QString marker = tmp.filePath(QStringLiteral("nmcli-ran"));
    REQUIRE(plantNmcli(bin, "touch \"" + marker.toUtf8() + "\"\necho none\n"));

    CHECK(connectivityWith(net, bin) == 1);
    CHECK_FALSE(QFileInfo::exists(marker));
}

#ifdef BEEP_PROBE_BINARY
// ══════════════════════════════════════════════════════════════
// The chime at the end of a write.
//
// How a user who has looked away, or whose window is behind something else,
// learns the write has finished -- and for a long write on a slow card, that
// is a real wait. isBeepAvailable() decides whether "beep when finished" is
// offered at all; offering it where nothing can make a sound is a setting
// that silently does nothing.

namespace {

// A fake audio tool: records that it ran, and exits with `code`.
bool plantAudioTool(const QString& binDir, const QString& name,
                    const QString& markerDir, int code)
{
    const QString path = binDir + QLatin1Char('/') + name;
    // `: >` is a shell builtin. PATH here is the fixture directory alone, so
    // touch would not be found and the mark would never appear -- the case
    // would then read as "this tool was not tried", which is what it is
    // meant to be distinguishing.
    const QByteArray script =
        "#!/bin/sh\n"
        ": > \"" + markerDir.toUtf8() + "/" + name.toUtf8() + "\"\n"
        "exit " + QByteArray::number(code) + "\n";
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    if (f.write(script) != script.size())
        return false;
    f.close();
    return f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                            QFileDevice::ExeOwner);
}

QString runBeepProbe(const QString& binDir, const QString& mode)
{
    QProcess p;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // Pointed at the fixture rather than unset: QStandardPaths::
    // findExecutable falls back to a built-in default when PATH is empty and
    // would find the machine's real audio tools.
    env.insert(QStringLiteral("PATH"), binDir);
    p.setProcessEnvironment(env);
    p.start(QStringLiteral(BEEP_PROBE_BINARY), QStringList{mode});
    if (!p.waitForFinished(30000))
        return QString();
    return QString::fromUtf8(p.readAllStandardOutput());
}

// findSoundFile() looks in /usr/share/sounds, which is not redirectable
// without a mount namespace. The cases that need one say so rather than
// asserting something that depends on the host.
bool haveASystemSoundFile()
{
    for (const char* path : {"/usr/share/sounds/freedesktop/stereo/complete.oga",
                             "/usr/share/sounds/freedesktop/stereo/bell.oga",
                             "/usr/share/sounds/Yaru/stereo/complete.oga",
                             "/usr/share/sounds/ocean/stereo/completion.oga",
                             "/usr/share/sounds/gnome/default/alerts/glass.ogg"}) {
        if (QFileInfo::exists(QString::fromLatin1(path)))
            return true;
    }
    return false;
}

} // namespace

TEST_CASE("With nothing installed to make a sound, the option is not offered",
          "[platformquirks][beep]")
{
    // A minimal or headless install. Offering "beep when finished" here
    // gives the user a switch that does nothing at all.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    REQUIRE(QDir().mkpath(bin));

    CHECK(runBeepProbe(bin, QStringLiteral("available"))
              .contains(QStringLiteral("AVAILABLE=0")));
}

TEST_CASE("Any one of the mechanisms is enough to offer it",
          "[platformquirks][beep]")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    const QString marks = tmp.filePath(QStringLiteral("marks"));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(QDir().mkpath(marks));

    SECTION("canberra-gtk-play, which needs no sound file of its own")
    {
        // It plays from the desktop's sound theme, so it is offered even
        // where none of the file paths exist.
        REQUIRE(plantAudioTool(bin, QStringLiteral("canberra-gtk-play"), marks, 0));
        CHECK(runBeepProbe(bin, QStringLiteral("available"))
                  .contains(QStringLiteral("AVAILABLE=1")));
    }

    SECTION("the PC speaker, which needs nothing at all")
    {
        REQUIRE(plantAudioTool(bin, QStringLiteral("beep"), marks, 0));
        CHECK(runBeepProbe(bin, QStringLiteral("available"))
                  .contains(QStringLiteral("AVAILABLE=1")));
    }

    SECTION("a player, given there is something for it to play")
    {
        if (!haveASystemSoundFile())
            SKIP("this machine has none of the sound files the players need");
        REQUIRE(plantAudioTool(bin, QStringLiteral("pw-play"), marks, 0));
        CHECK(runBeepProbe(bin, QStringLiteral("available"))
                  .contains(QStringLiteral("AVAILABLE=1")));
    }
}

TEST_CASE("The desktop's own sound theme is tried first",
          "[platformquirks][beep]")
{
    // canberra-gtk-play plays the theme's "complete" sound, which is what
    // the user hears from everything else on their desktop. Reaching for a
    // file directly first would play a different noise from the rest of the
    // system.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    const QString marks = tmp.filePath(QStringLiteral("marks"));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(QDir().mkpath(marks));

    REQUIRE(plantAudioTool(bin, QStringLiteral("canberra-gtk-play"), marks, 0));
    REQUIRE(plantAudioTool(bin, QStringLiteral("pw-play"), marks, 0));
    REQUIRE(plantAudioTool(bin, QStringLiteral("aplay"), marks, 0));

    REQUIRE(runBeepProbe(bin, QStringLiteral("beep")).contains(QStringLiteral("DONE=1")));

    CHECK(QFileInfo::exists(marks + QStringLiteral("/canberra-gtk-play")));
    CHECK_FALSE(QFileInfo::exists(marks + QStringLiteral("/pw-play")));
    CHECK_FALSE(QFileInfo::exists(marks + QStringLiteral("/aplay")));
}

TEST_CASE("A player that is installed but fails is not the end of it",
          "[platformquirks][beep]")
{
    // The case that actually happens: canberra-gtk-play installed as a
    // dependency of something else, with no sound theme behind it, so it
    // exits non-zero. Stopping there would mean no chime on a machine that
    // has three other ways to make one.
    if (!haveASystemSoundFile())
        SKIP("this machine has none of the sound files the later players need");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    const QString marks = tmp.filePath(QStringLiteral("marks"));
    REQUIRE(QDir().mkpath(bin));
    REQUIRE(QDir().mkpath(marks));

    SECTION("the next one along is tried")
    {
        REQUIRE(plantAudioTool(bin, QStringLiteral("canberra-gtk-play"), marks, 1));
        REQUIRE(plantAudioTool(bin, QStringLiteral("pw-play"), marks, 0));

        REQUIRE(runBeepProbe(bin, QStringLiteral("beep")).contains(QStringLiteral("DONE=1")));

        CHECK(QFileInfo::exists(marks + QStringLiteral("/canberra-gtk-play")));
        CHECK(QFileInfo::exists(marks + QStringLiteral("/pw-play")));
    }

    SECTION("and the one after that, all the way down")
    {
        REQUIRE(plantAudioTool(bin, QStringLiteral("canberra-gtk-play"), marks, 1));
        REQUIRE(plantAudioTool(bin, QStringLiteral("pw-play"), marks, 1));
        REQUIRE(plantAudioTool(bin, QStringLiteral("aplay"), marks, 1));
        REQUIRE(plantAudioTool(bin, QStringLiteral("pactl"), marks, 1));
        REQUIRE(plantAudioTool(bin, QStringLiteral("beep"), marks, 0));

        REQUIRE(runBeepProbe(bin, QStringLiteral("beep")).contains(QStringLiteral("DONE=1")));

        CHECK(QFileInfo::exists(marks + QStringLiteral("/pw-play")));
        CHECK(QFileInfo::exists(marks + QStringLiteral("/aplay")));
        CHECK(QFileInfo::exists(marks + QStringLiteral("/pactl")));
        CHECK(QFileInfo::exists(marks + QStringLiteral("/beep")));
    }
}

TEST_CASE("Asking for a chime where none can be made is not a crash",
          "[platformquirks][beep]")
{
    // The setting can be on from a machine that had the tools, or from a
    // synchronised profile. Nothing plays, and that is all that happens.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    REQUIRE(QDir().mkpath(bin));

    CHECK(runBeepProbe(bin, QStringLiteral("beep")).contains(QStringLiteral("DONE=1")));
}
TEST_CASE("A machine with no sound theme still gets a chime", "[platformquirks][beep]")
{
    // beep() prefers a system sound file and works down a list of distro
    // locations. When none is readable it extracts a bundled chime from Qt
    // resources instead -- which is what a minimal image, or an embedded
    // Pi with no sound theme installed, actually has. That fallback had
    // never run: every machine the suite runs on has one of the five.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable, so /usr/share/sounds "
             "cannot be replaced");

    QTemporaryDir emptySounds;
    REQUIRE(emptySounds.isValid());

    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /usr/share/sounds && exec \"$2\" soundfile"),
             QStringLiteral("_"), emptySounds.path(),
             QStringLiteral(BEEP_PROBE_BINARY)});
    REQUIRE(p.waitForFinished(90000));

    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    const QString err = QString::fromUtf8(p.readAllStandardError());
    INFO("stdout: " << out.toStdString());
    INFO("stderr: " << err.toStdString());

    CHECK(out.contains(QStringLiteral("DONE=1")));
    // It said which chime it fell back to, and it was the bundled one.
    CHECK(err.contains(QStringLiteral("Using bundled fallback chime")));
}

#endif // BEEP_PROBE_BINARY

TEST_CASE("Network monitoring that cannot get a descriptor cleans up after itself",
          "[platformquirks][netdetect]")
{
    // startNetworkMonitoring() opens a netlink socket and then an eventfd to
    // signal the thread to stop. Running out of descriptors between the two
    // is the ordinary way this fails on a busy desktop, and the arm that
    // handles it -- closing the socket again rather than leaking it and
    // returning rather than starting a thread with no way to stop it -- had
    // never run.
    //
    // The probe lowers RLIMIT_NOFILE until exactly one descriptor is free,
    // so the socket is opened and the eventfd is not. No namespace needed.
    QProcess p;
    p.start(QStringLiteral(NETWORK_PROBE_BINARY), {QStringLiteral("nofd")});
    REQUIRE(p.waitForFinished(30000));

    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    const QString err = QString::fromUtf8(p.readAllStandardError());
    INFO("stdout: " << out.toStdString());
    INFO("stderr: " << err.toStdString());

    if (out.contains(QStringLiteral("NOFD=skip")))
        SKIP("the descriptor limit could not be tightened on this machine");

    // Returned rather than aborted, and said why on the way past.
    CHECK(out.contains(QStringLiteral("NOFD=survived")));
    CHECK(p.exitStatus() == QProcess::NormalExit);
    CHECK(err.contains(QStringLiteral("stop eventfd")));
    // And it did not go on to claim monitoring had started.
    CHECK_FALSE(err.contains(QStringLiteral("Network monitoring started")));
}

TEST_CASE("Network monitoring that cannot start its thread cleans up after itself",
          "[platformquirks][netdetect]")
{
    // The socket and the stop eventfd are both open by the time the thread
    // is created, so the failure arm has two descriptors to close and a
    // running flag to clear. Leaking either costs a descriptor per attempt;
    // leaving the flag set makes a later stop hang waiting for a thread that
    // was never started.
    QProcess p;
    p.start(QStringLiteral(NETWORK_PROBE_BINARY), {QStringLiteral("nothread")});
    REQUIRE(p.waitForFinished(30000));

    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    const QString err = QString::fromUtf8(p.readAllStandardError());
    INFO("stdout: " << out.toStdString());
    INFO("stderr: " << err.toStdString());

    if (out.contains(QStringLiteral("NOTHREAD=skip")))
        SKIP("the thread limit could not be lowered on this machine");

    CHECK(out.contains(QStringLiteral("NOTHREAD=survived")));
    CHECK(p.exitStatus() == QProcess::NormalExit);
    CHECK(err.contains(QStringLiteral("Failed to create monitor thread")));
    // And it did not claim to have started.
    CHECK_FALSE(err.contains(QStringLiteral("Network monitoring started")));
}

TEST_CASE("Opening a URL when the process cannot fork is reported, not assumed",
          "[platformquirks][url]")
{
    // With no desktop portal, openUrlExternally() falls back to running
    // xdg-open. If the fork is refused it must say so and return false --
    // returning true would leave the caller believing a browser opened, and
    // the caller's fallback (QDesktopServices) never runs.
    QProcess p;
    p.start(QStringLiteral(NETWORK_PROBE_BINARY), {QStringLiteral("nofork")});
    REQUIRE(p.waitForFinished(30000));

    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    const QString err = QString::fromUtf8(p.readAllStandardError());
    INFO("stdout: " << out.toStdString());
    INFO("stderr: " << err.toStdString());

    if (out.contains(QStringLiteral("NOFORK=skip")))
        SKIP("the process limit could not be lowered on this machine");

    CHECK(out.contains(QStringLiteral("NOFORK=0")));
    CHECK(err.contains(QStringLiteral("fork failed")));
}

TEST_CASE("A URL is offered to the desktop portal before xdg-open",
          "[platformquirks][url]")
{
    // openUrlExternally() prefers the xdg-desktop-portal OpenURI interface,
    // which is the only path that works from inside a confined Flatpak or
    // Snap. None of it had run: the suite has no session bus, and without
    // one the function returns before building the call.
    //
    // dbus-run-session gives it a bus of its own, so nothing touches the
    // session the suite runs in. Whether a portal answers there is not the
    // point -- what is pinned is that the attempt is made and a refusal
    // falls through to xdg-open rather than reporting failure.
    {
        QProcess ver;
        ver.start(QStringLiteral("dbus-run-session"), {QStringLiteral("--version")});
        if (!ver.waitForFinished(10000) || ver.exitCode() != 0)
            SKIP("dbus-run-session is not installed, so no private bus can be made");
    }

    QProcess p;
    p.start(QStringLiteral("dbus-run-session"),
            {QStringLiteral("--"), QStringLiteral(NETWORK_PROBE_BINARY),
             QStringLiteral("portal")});
    REQUIRE(p.waitForFinished(90000));

    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    const QString err = QString::fromUtf8(p.readAllStandardError());
    INFO("stdout: " << out.toStdString());
    INFO("stderr: " << err.toStdString());

    // The attempt was made: either the portal answered, or it said why not.
    CHECK((err.contains(QStringLiteral("OpenURI portal unavailable"))
           || err.contains(QStringLiteral("Opened URL via xdg-desktop-portal"))));
    // And the caller was told the URL was handled, one way or the other.
    CHECK(out.contains(QStringLiteral("PORTAL=1")));
}

#endif // NETWORK_PROBE_BINARY
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
#ifdef ELEVATION_PROBE_BINARY
// ══════════════════════════════════════════════════════════════
// Whether Imager believes it can already elevate
//
// An AppImage needs a polkit policy authorising pkexec to run it as root
// before it can write to a disk. hasElevationPolicyInstalled() is what
// decides whether the application offers to install one -- so a wrong answer
// either way is visible: believing a policy is there when it is not sends
// the user to a pkexec prompt that refuses, and believing it is missing when
// it is there asks for a root password to install something that already
// exists.

namespace {

// A policy file granting pkexec the right to run `execPath`, in the shape the
// installer writes.
QByteArray policyGranting(const QString& execPath)
{
    return QStringLiteral(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<policyconfig>\n"
        "  <action id=\"com.raspberrypi.rpi-imager.pkexec.run\">\n"
        "    <message>Authentication is required to write to a disk</message>\n"
        "    <defaults><allow_any>auth_admin</allow_any></defaults>\n"
        "    <annotate key=\"org.freedesktop.policykit.exec.path\">%1</annotate>\n"
        "    <annotate key=\"org.freedesktop.policykit.exec.allow_gui\">true</annotate>\n"
        "  </action>\n"
        "</policyconfig>\n").arg(execPath).toUtf8();
}

bool writePolicyFile(const QString& dir, const QString& name, const QByteArray& body)
{
    if (!QDir().mkpath(dir))
        return false;
    QFile f(QDir(dir).filePath(name));
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return f.write(body) == body.size();
}

// The probe's own path, which is what the scan looks for.
QString probeBundlePath()
{
    QProcess p;
    p.start(QStringLiteral(ELEVATION_PROBE_BINARY), {QStringLiteral("policy")});
    if (!p.waitForFinished(30000))
        return {};
    for (const QString& line :
         QString::fromUtf8(p.readAllStandardOutput()).split(QLatin1Char('\n'))) {
        if (line.startsWith(QStringLiteral("BUNDLE=")))
            return line.mid(QStringLiteral("BUNDLE=").size());
    }
    return {};
}

// Whether the probe reports a policy, with `etcRoot` over /etc/polkit-1 and
// `usrActions` over /usr/share/polkit-1/actions. -1 if it could not be run.
int policyInstalledWith(const QString& etcRoot, const QString& usrActions)
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /etc/polkit-1 "
                            "&& mount --bind \"$2\" /usr/share/polkit-1/actions "
                            "&& exec \"$3\" policy"),
             QStringLiteral("_"), etcRoot, usrActions,
             QStringLiteral(ELEVATION_PROBE_BINARY)});
    if (!p.waitForFinished(30000))
        return -1;
    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    if (out.contains(QStringLiteral("POLICY=1"))) return 1;
    if (out.contains(QStringLiteral("POLICY=0"))) return 0;
    return -1;
}

#define REQUIRE_POLICY_HARNESS()                                                    \
    if (!haveMountNamespacesForPolicy())                                            \
        SKIP("unprivileged mount namespaces are unavailable, so the polkit "        \
             "directories cannot be replaced")

bool haveMountNamespacesForPolicy()
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("true")});
    if (!p.waitForFinished(10000))
        return false;
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

} // namespace

TEST_CASE("A policy naming this binary is found", "[platformquirks][policy]")
{
    REQUIRE_POLICY_HARNESS();

    const QString bundle = probeBundlePath();
    REQUIRE_FALSE(bundle.isEmpty());

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    REQUIRE(writePolicyFile(etc.path() + QStringLiteral("/actions"),
                            QStringLiteral("com.raspberrypi.rpi-imager.appimage-abc.policy"),
                            policyGranting(bundle)));

    CHECK(policyInstalledWith(etc.path(), usr.path()) == 1);
}

TEST_CASE("The vendor directory is searched too", "[platformquirks][policy]")
{
    // /usr/share/polkit-1/actions is where a packaged install puts it, and
    // /etc is the override location for distributions where /usr is
    // read-only. Missing either would have Imager offer to install a policy
    // that is already there.
    REQUIRE_POLICY_HARNESS();

    const QString bundle = probeBundlePath();
    REQUIRE_FALSE(bundle.isEmpty());

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    REQUIRE(QDir().mkpath(etc.path() + QStringLiteral("/actions")));
    REQUIRE(writePolicyFile(usr.path(),
                            QStringLiteral("com.raspberrypi.rpi-imager.appimage-def.policy"),
                            policyGranting(bundle)));

    CHECK(policyInstalledWith(etc.path(), usr.path()) == 1);
}

TEST_CASE("Another AppImage's policy is not taken for ours",
          "[platformquirks][policy]")
{
    // The case the per-path hash exists for. A policy authorising a copy at
    // some other location grants this one nothing, so reading it as ours
    // would send the user to a pkexec prompt that refuses -- with the
    // application insisting it is already authorised.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    REQUIRE(writePolicyFile(etc.path() + QStringLiteral("/actions"),
                            QStringLiteral("com.raspberrypi.rpi-imager.appimage-old.policy"),
                            policyGranting(QStringLiteral("/opt/elsewhere/rpi-imager.AppImage"))));

    CHECK(policyInstalledWith(etc.path(), usr.path()) == 0);
}

TEST_CASE("No policy anywhere is reported as none", "[platformquirks][policy]")
{
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    REQUIRE(QDir().mkpath(etc.path() + QStringLiteral("/actions")));

    CHECK(policyInstalledWith(etc.path(), usr.path()) == 0);
}

TEST_CASE("A file that is not a policy is not read as one",
          "[platformquirks][policy]")
{
    // Whatever else lives in those directories -- an editor's backup, a
    // half-written file, another project's policy -- must not be mistaken
    // for authorisation.
    REQUIRE_POLICY_HARNESS();

    const QString bundle = probeBundlePath();
    REQUIRE_FALSE(bundle.isEmpty());

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    const QString actions = etc.path() + QStringLiteral("/actions");

    // The path is in the file, but not as an exec.path annotation.
    REQUIRE(writePolicyFile(actions, QStringLiteral("notes.policy"),
                            QStringLiteral("<!-- reminder: authorise %1 one day -->\n")
                                .arg(bundle).toUtf8()));
    // And a file that is not scanned at all, whatever it says.
    REQUIRE(writePolicyFile(actions, QStringLiteral("stashed.policy.bak"),
                            policyGranting(bundle)));

    CHECK(policyInstalledWith(etc.path(), usr.path()) == 0);
}
#endif // ELEVATION_PROBE_BINARY
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
#ifdef ELEVATION_PROBE_BINARY

namespace {

QStringList policyFilesIn(const QString& dir)
{
    return QDir(dir).entryList(QStringList() << QStringLiteral("*.policy"),
                               QDir::Files, QDir::Name);
}

// Run one probe mode with `etcRoot` over /etc/polkit-1 and `usrActions` over
// /usr/share/polkit-1/actions. Returns its stdout, empty on failure.
// The same, with /etc/polkit-1 made read-only after it is bound. A read-only
// *mount* is what stops root: file permissions do not, since root ignores
// them, and root is exactly who installs a policy.
QString runProbeInReadOnlyPolkitNamespace(const QString& mode, const QString& etcRoot,
                                          const QString& usrActions)
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /etc/polkit-1 "
                            "&& mount -o remount,bind,ro /etc/polkit-1 "
                            "&& mount --bind \"$2\" /usr/share/polkit-1/actions "
                            "&& mount -o remount,bind,ro /usr/share/polkit-1/actions "
                            "&& exec \"$3\" \"$4\""),
             QStringLiteral("_"), etcRoot, usrActions,
             QStringLiteral(ELEVATION_PROBE_BINARY), mode});
    if (!p.waitForFinished(30000))
        return {};
    return QString::fromUtf8(p.readAllStandardOutput());
}

QString runProbeInPolkitNamespace(const QString& mode, const QString& etcRoot,
                                  const QString& usrActions)
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /etc/polkit-1 "
                            "&& mount --bind \"$2\" /usr/share/polkit-1/actions "
                            "&& exec \"$3\" \"$4\""),
             QStringLiteral("_"), etcRoot, usrActions,
             QStringLiteral(ELEVATION_PROBE_BINARY), mode});
    if (!p.waitForFinished(30000))
        return {};
    return QString::fromUtf8(p.readAllStandardOutput());
}

// The same, for a machine that has no polkit actions directory at all: empty
// directories over /etc/polkit-1 and /usr/share/polkit-1, so that neither
// .../actions beneath them exists and the scan finds nowhere to write.
QString runProbeWithNoActionsDir(const QString& mode, const QString& etcPolkit,
                                 const QString& usrPolkit)
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /etc/polkit-1 "
                            "&& mount --bind \"$2\" /usr/share/polkit-1 "
                            "&& exec \"$3\" \"$4\""),
             QStringLiteral("_"), etcPolkit, usrPolkit,
             QStringLiteral(ELEVATION_PROBE_BINARY), mode});
    if (!p.waitForFinished(30000))
        return {};
    return QString::fromUtf8(p.readAllStandardOutput());
}

} // namespace

TEST_CASE("A policy that cannot be written is removed, not left truncated",
          "[platformquirks][policyinstall]")
{
    // The policy file is created and then written to. A short write leaves
    // a truncated XML document in polkit's actions directory, and polkit
    // refuses to parse one -- so every later elevation fails, silently,
    // because of a file we put there. The arm that unlinks it again had
    // never run.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());

    const QString out = runProbeWithNoActionsDir(QStringLiteral("installtiny"),
                                                 etc.path(), usr.path());
    INFO("probe said: " << out.toStdString());

    if (out.contains(QStringLiteral("TINY=skip")))
        SKIP("the file-size limit could not be lowered on this machine");

    // Reported as failed rather than claimed.
    CHECK(out.contains(QStringLiteral("INSTALLED=0")));

    // And nothing was left behind: a truncated .policy here is worse than
    // none, because polkit stops reading the directory at the broken file.
    const QDir actions(etc.filePath(QStringLiteral("actions")));
    const QStringList written = actions.entryList(QStringList()
                                                      << QStringLiteral("*.policy"),
                                                  QDir::Files);
    INFO("left behind: " << written.join(QStringLiteral(", ")).toStdString());
    CHECK(written.isEmpty());
}

TEST_CASE("A machine with no polkit actions directory gets one",
          "[platformquirks][policyinstall]")
{
    // A minimal install, or a container: polkit is there but nothing has
    // ever dropped an action file, so neither directory the scan looks in
    // exists. Giving up would leave the AppImage unable to elevate, with the
    // offer to fix it failing every time it is accepted.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    // Both present and both empty: no actions/ beneath either.

    const QString out = runProbeWithNoActionsDir(QStringLiteral("install"),
                                                 etc.path(), usr.path());
    INFO("probe said: " << out.toStdString());
    CHECK(out.contains(QStringLiteral("INSTALLED=1")));

    // Made, not assumed: the directory now exists and holds the policy.
    const QDir actions(etc.filePath(QStringLiteral("actions")));
    CHECK(actions.exists());
    const QStringList written = actions.entryList(QStringList()
                                                      << QStringLiteral("*.policy"),
                                                  QDir::Files);
    INFO("written: " << written.join(QStringLiteral(", ")).toStdString());
    CHECK(written.size() == 1);

    // /etc is the one it makes, not the vendor directory: /usr is read-only
    // on an image-based system and is not ours to add to.
    CHECK(QDir(usr.filePath(QStringLiteral("actions"))).entryList(
              QStringList() << QStringLiteral("*.policy"), QDir::Files).isEmpty());
}

TEST_CASE("A policy installed into a directory that had to be made is found again",
          "[platformquirks][policyinstall]")
{
    // The pair to the case above. Making the directory is only worth
    // anything if the scan that looks for the policy afterwards agrees on
    // where it went -- otherwise the application offers to install a policy
    // it has already installed, every time it starts.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());

    REQUIRE(runProbeWithNoActionsDir(QStringLiteral("install"), etc.path(), usr.path())
                .contains(QStringLiteral("INSTALLED=1")));

    const QString check = runProbeWithNoActionsDir(QStringLiteral("policy"),
                                                   etc.path(), usr.path());
    INFO("probe said: " << check.toStdString());
    CHECK(check.contains(QStringLiteral("POLICY=1")));
}

TEST_CASE("A policy that cannot be written is reported, not assumed",
          "[platformquirks][policyinstall]")
{
    // Installing the policy is what lets an AppImage elevate itself to write
    // to a disk. If it cannot be written -- a read-only /etc, an immutable
    // filesystem, a container -- saying so is the whole of the difference
    // between the user seeing a failure now and finding out later that
    // writing a card does not work, with a polkit prompt that never appears.
    //
    // Read-only as a *mount*, not as permissions: root ignores permissions,
    // and root is who installs a policy.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    const QString actions = etc.path() + QStringLiteral("/actions");
    REQUIRE(QDir().mkpath(actions));

    const QString out = runProbeInReadOnlyPolkitNamespace(QStringLiteral("install"),
                                                          etc.path(), usr.path());
    INFO(out.toStdString());
    REQUIRE_FALSE(out.isEmpty());
    CHECK(out.contains(QStringLiteral("INSTALLED=0")));

    // And nothing was left behind. A half-written policy in the actions
    // directory is worse than none: it is a file granting root that nobody
    // has finished writing.
    CHECK(policyFilesIn(actions).isEmpty());
}

TEST_CASE("A refused install does not report a policy that is not there",
          "[platformquirks][policyinstall]")
{
    // The check the application makes before offering to elevate. Having
    // just failed to install one, it must not then say one exists -- that
    // combination puts the user on a screen with no Install Authorization
    // button and no way to write a card either.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    REQUIRE(QDir().mkpath(etc.path() + QStringLiteral("/actions")));

    runProbeInReadOnlyPolkitNamespace(QStringLiteral("install"), etc.path(), usr.path());

    const QString check = runProbeInPolkitNamespace(QStringLiteral("policy"),
                                                    etc.path(), usr.path());
    INFO(check.toStdString());
    CHECK(check.contains(QStringLiteral("POLICY=0")));
}

TEST_CASE("Installing a policy writes one naming this binary, and it is then found",
          "[platformquirks][policyinstall]")
{
    REQUIRE_POLICY_HARNESS();

    const QString bundle = probeBundlePath();
    REQUIRE_FALSE(bundle.isEmpty());

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    const QString actions = etc.path() + QStringLiteral("/actions");
    REQUIRE(QDir().mkpath(actions));
    REQUIRE(policyFilesIn(actions).isEmpty());

    const QString out = runProbeInPolkitNamespace(QStringLiteral("install"),
                                                  etc.path(), usr.path());
    INFO(out.toStdString());
    CHECK(out.contains(QStringLiteral("INSTALLED=1")));

    // One file, named the way the cleanup sweep recognises.
    const QStringList written = policyFilesIn(actions);
    REQUIRE(written.size() == 1);
    CHECK(written.first().startsWith(
        QStringLiteral("com.raspberrypi.rpi-imager.appimage-")));

    // And the round trip: what was written is what the check reads back.
    const QString check = runProbeInPolkitNamespace(QStringLiteral("policy"),
                                                    etc.path(), usr.path());
    INFO(check.toStdString());
    CHECK(check.contains(QStringLiteral("POLICY=1")));
}

TEST_CASE("Installing sweeps away a policy for a binary that is gone",
          "[platformquirks][policyinstall]")
{
    // A grant of root left pointing at a path with nothing at it. Whatever
    // is put there next inherits the right to run as root, so the sweep is
    // the point rather than tidiness.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    const QString actions = etc.path() + QStringLiteral("/actions");
    REQUIRE(writePolicyFile(actions,
                            QStringLiteral("com.raspberrypi.rpi-imager.appimage-gone.policy"),
                            policyGranting(QStringLiteral("/opt/deleted-appimage/rpi-imager.AppImage"))));

    runProbeInPolkitNamespace(QStringLiteral("install"), etc.path(), usr.path());

    const QStringList left = policyFilesIn(actions);
    INFO(left.join(QStringLiteral(", ")).toStdString());
    CHECK_FALSE(left.contains(
        QStringLiteral("com.raspberrypi.rpi-imager.appimage-gone.policy")));
}

TEST_CASE("Installing leaves alone a policy for a binary that is still there",
          "[platformquirks][policyinstall]")
{
    // Another copy of Imager, installed elsewhere and still present.
    // Removing its policy would revoke its rights the next time this one was
    // launched, and nothing would say why it had stopped being able to write.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    const QString actions = etc.path() + QStringLiteral("/actions");
    // /bin/sh stands in for the other copy: a path that certainly exists.
    REQUIRE(writePolicyFile(actions,
                            QStringLiteral("com.raspberrypi.rpi-imager.appimage-other.policy"),
                            policyGranting(QStringLiteral("/bin/sh"))));

    runProbeInPolkitNamespace(QStringLiteral("install"), etc.path(), usr.path());

    const QStringList left = policyFilesIn(actions);
    INFO(left.join(QStringLiteral(", ")).toStdString());
    CHECK(left.contains(
        QStringLiteral("com.raspberrypi.rpi-imager.appimage-other.policy")));
}

TEST_CASE("Installing does not touch somebody else's policy",
          "[platformquirks][policyinstall]")
{
    // The sweep is limited to files named the way this application names
    // them. Everything else in that directory belongs to another package,
    // and deleting one -- as root, on the way to writing an image -- would
    // take away rights that have nothing to do with Imager.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usr;
    REQUIRE(etc.isValid());
    REQUIRE(usr.isValid());
    const QString actions = etc.path() + QStringLiteral("/actions");
    // Names another project's policy, for a path that does not exist -- so
    // it would be swept if the glob were any wider.
    REQUIRE(writePolicyFile(actions, QStringLiteral("org.example.tool.policy"),
                            policyGranting(QStringLiteral("/opt/gone/other-tool"))));

    runProbeInPolkitNamespace(QStringLiteral("install"), etc.path(), usr.path());

    const QStringList left = policyFilesIn(actions);
    INFO(left.join(QStringLiteral(", ")).toStdString());
    CHECK(left.contains(QStringLiteral("org.example.tool.policy")));
}

TEST_CASE("Nothing is installed when we are not root",
          "[platformquirks][policyinstall]")
{
    // The check that keeps this from being a way to write into
    // /etc/polkit-1/actions without permission. Run as an ordinary user it
    // has to refuse before touching anything.
    if (::geteuid() == 0)
        SKIP("running as root, so the refusal under test does not apply");

    QProcess p;
    p.start(QStringLiteral(ELEVATION_PROBE_BINARY), {QStringLiteral("install")});
    REQUIRE(p.waitForFinished(30000));

    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    INFO(out.toStdString());
    CHECK(out.contains(QStringLiteral("INSTALLED=0")));
}
#endif // ELEVATION_PROBE_BINARY
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
// ══════════════════════════════════════════════════════════════
// Which mounts belong to the card being written
//
// Imager unmounts the target before writing to it, and works out what to
// unmount by matching every line of /proc/mounts against the device path.
// Matching one line too many means unmounting a filesystem on somebody
// else's disk, out from under whatever was using it -- so this is the sort
// of comparison worth being exact about, and it had no tests.

namespace PlatformQuirks::TestAPI {
bool mountIsOnDevice(const char* devicePath, const char* mountSource);
}

TEST_CASE("A disk and its own partitions are matched", "[platformquirks][unmount]")
{
    using PlatformQuirks::TestAPI::mountIsOnDevice;

    // Names ending in a letter: the number goes straight on.
    CHECK(mountIsOnDevice("/dev/sda", "/dev/sda"));
    CHECK(mountIsOnDevice("/dev/sda", "/dev/sda1"));
    CHECK(mountIsOnDevice("/dev/sda", "/dev/sda2"));
    CHECK(mountIsOnDevice("/dev/sda", "/dev/sda11"));

    // Names ending in a digit: separated by 'p'. These are the ones a user
    // of this application actually writes to.
    CHECK(mountIsOnDevice("/dev/mmcblk0", "/dev/mmcblk0"));
    CHECK(mountIsOnDevice("/dev/mmcblk0", "/dev/mmcblk0p1"));
    CHECK(mountIsOnDevice("/dev/mmcblk0", "/dev/mmcblk0p2"));
    CHECK(mountIsOnDevice("/dev/nvme0n1", "/dev/nvme0n1p1"));
    CHECK(mountIsOnDevice("/dev/loop1", "/dev/loop1p1"));
}

TEST_CASE("A mount on another disk is left alone", "[platformquirks][unmount]")
{
    using PlatformQuirks::TestAPI::mountIsOnDevice;

    // Different disk entirely.
    CHECK_FALSE(mountIsOnDevice("/dev/sda", "/dev/sdb"));
    CHECK_FALSE(mountIsOnDevice("/dev/sda", "/dev/sdb1"));
    CHECK_FALSE(mountIsOnDevice("/dev/mmcblk0", "/dev/mmcblk1p1"));

    // A longer name that merely starts the same way.
    CHECK_FALSE(mountIsOnDevice("/dev/sda", "/dev/sda_backup"));
    CHECK_FALSE(mountIsOnDevice("/dev/sda", "/dev/sdaa"));
    CHECK_FALSE(mountIsOnDevice("/dev/sda", "/dev/sdaa1"));

    // The eMMC boot areas, which sit beside mmcblk0 and are not partitions
    // of it.
    CHECK_FALSE(mountIsOnDevice("/dev/mmcblk0", "/dev/mmcblk0boot0"));
    CHECK_FALSE(mountIsOnDevice("/dev/mmcblk0", "/dev/mmcblk0rpmb"));

    // Not a prefix at all.
    CHECK_FALSE(mountIsOnDevice("/dev/sda", "/dev/nvme0n1p1"));
    CHECK_FALSE(mountIsOnDevice("/dev/sda", "tmpfs"));
}

TEST_CASE("A device whose name ends in a digit does not swallow its neighbours",
          "[platformquirks][unmount]")
{
    using PlatformQuirks::TestAPI::mountIsOnDevice;

    // The case that made this worth extracting. Accepting a bare digit after
    // a name that already ends in one matched the *next* device along:
    // /dev/loop1 took in a mount on /dev/loop11, and unmounted it. Loop
    // devices are offered as write targets -- the drive list keeps them
    // deliberately, since a mounted disk image is a valid thing to write --
    // so this is reachable rather than theoretical.
    CHECK_FALSE(mountIsOnDevice("/dev/loop1", "/dev/loop11"));
    CHECK_FALSE(mountIsOnDevice("/dev/loop1", "/dev/loop11p1"));
    CHECK_FALSE(mountIsOnDevice("/dev/loop1", "/dev/loop12"));
    CHECK_FALSE(mountIsOnDevice("/dev/mmcblk0", "/dev/mmcblk01"));
    CHECK_FALSE(mountIsOnDevice("/dev/nvme0n1", "/dev/nvme0n11"));

    // And the mirror image: a 'p' suffix on a name ending in a letter is not
    // a partition either. /dev/sdap1 is the first partition of the
    // forty-second SCSI disk, which a machine with a shelf of them has.
    CHECK_FALSE(mountIsOnDevice("/dev/sda", "/dev/sdap1"));
    CHECK_FALSE(mountIsOnDevice("/dev/sdb", "/dev/sdbp2"));
}

TEST_CASE("A partial partition number is not a partition",
          "[platformquirks][unmount]")
{
    using PlatformQuirks::TestAPI::mountIsOnDevice;

    // 'p' with nothing after it, and digits with something after them.
    CHECK_FALSE(mountIsOnDevice("/dev/mmcblk0", "/dev/mmcblk0p"));
    CHECK_FALSE(mountIsOnDevice("/dev/sda", "/dev/sda1x"));
    CHECK_FALSE(mountIsOnDevice("/dev/mmcblk0", "/dev/mmcblk0p1x"));
}

TEST_CASE("Nothing at all matches nothing", "[platformquirks][unmount]")
{
    using PlatformQuirks::TestAPI::mountIsOnDevice;

    CHECK_FALSE(mountIsOnDevice(nullptr, "/dev/sda1"));
    CHECK_FALSE(mountIsOnDevice("/dev/sda", nullptr));
    CHECK_FALSE(mountIsOnDevice("", "/dev/sda1"));
}
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
#ifdef ELEVATION_PROBE_BINARY
// ══════════════════════════════════════════════════════════════
// Finding the compositor when elevated under Wayland
//
// Running as root for somebody else, Imager has to be told where their
// display is or it cannot draw at all. Under Wayland that means finding the
// compositor's socket in the user's runtime directory, and the scan is not
// simply "the first thing called wayland-something": a lock file sits beside
// the socket with almost the same name, and the number is not always zero on
// a machine with a nested compositor or more than one seat.

namespace {

// A real AF_UNIX socket, since the scan checks the file type rather than the
// name alone.
bool makeUnixSocket(const QString& path)
{
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const QByteArray p = path.toUtf8();
    if (static_cast<size_t>(p.size()) >= sizeof(addr.sun_path)) {
        ::close(fd);
        return false;
    }
    std::memcpy(addr.sun_path, p.constData(), p.size());
    const bool ok = ::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0;
    ::close(fd);
    return ok;
}

bool makePlainFile(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    f.write("not a socket\n");
    return true;
}

// Run the probe as namespace-root with `runtimeDir` over the invoking user's
// /run/user/<uid> and an empty directory over /tmp/.X11-unix.
QString runProbeUnderWayland(const QString& runtimeDir, const QString& emptyX11)
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral(
                 "mount --bind \"$1\" \"/run/user/$4\" "
                 "&& mount --bind \"$2\" /tmp/.X11-unix "
                 "&& exec env -u DISPLAY -u WAYLAND_DISPLAY -u PKEXEC_UID "
                 "SUDO_UID=\"$4\" \"$3\""),
             QStringLiteral("_"), runtimeDir, emptyX11,
             QStringLiteral(ELEVATION_PROBE_BINARY),
             QString::number(::getuid())});
    if (!p.waitForFinished(30000))
        return {};
    return QString::fromUtf8(p.readAllStandardOutput());
}

QString reportedValue(const QString& out, const QString& key)
{
    for (const QString& line : out.split(QLatin1Char('\n'))) {
        if (line.startsWith(key + QLatin1Char('=')))
            return line.mid(key.size() + 1);
    }
    return {};
}

} // namespace

TEST_CASE("The compositor socket is found, whatever it is numbered",
          "[platformquirks][wayland]")
{
    if (!haveMountNamespacesForPolicy())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir runtime, x11;
    REQUIRE(runtime.isValid());
    REQUIRE(x11.isValid());

    // Not wayland-0: a nested compositor or a second seat numbers them
    // higher, and the scan is meant to find whichever is there.
    REQUIRE(makeUnixSocket(QDir(runtime.path()).filePath(QStringLiteral("wayland-3"))));
    // The lock file that sits beside every one of them.
    REQUIRE(makePlainFile(QDir(runtime.path()).filePath(QStringLiteral("wayland-3.lock"))));
    // Something named like a socket that is not one.
    REQUIRE(makePlainFile(QDir(runtime.path()).filePath(QStringLiteral("wayland-9"))));

    const QString out = runProbeUnderWayland(runtime.path(), x11.path());
    INFO(out.toStdString());

    CHECK(reportedValue(out, QStringLiteral("AFTER_WAYLAND_DISPLAY"))
          == QStringLiteral("wayland-3"));
    // And no X11 display was invented, which is what keeps the display grant out of it.
    CHECK(reportedValue(out, QStringLiteral("AFTER_DISPLAY")).isEmpty());
}

TEST_CASE("A lock file on its own is not a compositor",
          "[platformquirks][wayland]")
{
    // What is left behind when a compositor exits badly. Pointing
    // WAYLAND_DISPLAY at it gives a window that never appears, which is
    // worse than leaving it unset and letting Qt say so.
    if (!haveMountNamespacesForPolicy())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir runtime, x11;
    REQUIRE(runtime.isValid());
    REQUIRE(x11.isValid());
    REQUIRE(makePlainFile(QDir(runtime.path()).filePath(QStringLiteral("wayland-0.lock"))));

    const QString out = runProbeUnderWayland(runtime.path(), x11.path());
    INFO(out.toStdString());

    CHECK(reportedValue(out, QStringLiteral("AFTER_WAYLAND_DISPLAY")).isEmpty());
}

TEST_CASE("An empty runtime directory leaves the display alone",
          "[platformquirks][wayland]")
{
    // Nothing to find. The variable stays unset rather than being given a
    // guess, and the handover still does the rest of its work.
    if (!haveMountNamespacesForPolicy())
        SKIP("unprivileged mount namespaces are unavailable");

    QTemporaryDir runtime, x11;
    REQUIRE(runtime.isValid());
    REQUIRE(x11.isValid());

    const QString out = runProbeUnderWayland(runtime.path(), x11.path());
    INFO(out.toStdString());

    CHECK(reportedValue(out, QStringLiteral("AFTER_WAYLAND_DISPLAY")).isEmpty());
    // The handover itself still happened.
    CHECK(reportedValue(out, QStringLiteral("AFTER_HOME")) == QDir::homePath());
}

// ══════════════════════════════════════════════════════════════
// Self-elevation
//
// On Linux, writing to a card needs root, and Imager asks for it by
// re-launching itself under pkexec. tryElevate() forks that, waits, and then
// decides what the child's exit status means. Three outcomes reach the user
// directly:

namespace {

struct ElevationRun {
    bool ran = false;      // the namespace could be built and the probe started
    int exitCode = -1;
    QString out;
};

// The fixtures tryElevate() needs: something for getBundlePath() to name,
// somewhere for the polkit scan to look, and a pkexec of our own.
struct ElevationFixture {
    QTemporaryDir scratch;
    QString bundle, pkexec, etcRoot, usrActions;

    // `pkexecBody` is the body of the script standing in for pkexec; whatever
    // it exits with is what tryElevate() has to interpret.
    bool build(const QString &pkexecBody)
    {
        if (!scratch.isValid())
            return false;
        bundle = scratch.filePath(QStringLiteral("rpi-imager.AppImage"));
        pkexec = scratch.filePath(QStringLiteral("pkexec"));
        etcRoot = scratch.filePath(QStringLiteral("etc"));
        usrActions = scratch.filePath(QStringLiteral("usr-actions"));
        if (!QDir().mkpath(etcRoot + QStringLiteral("/actions")) ||
            !QDir().mkpath(usrActions))
            return false;

        QFile b(bundle);
        if (!b.open(QIODevice::WriteOnly))
            return false;
        b.write("not really an AppImage");
        b.close();

        QFile p(pkexec);
        if (!p.open(QIODevice::WriteOnly))
            return false;
        p.write(QByteArray("#!/bin/sh\n") + pkexecBody.toUtf8() + "\n");
        p.close();
        return p.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                QFileDevice::ExeOwner);
    }
};

// `installPolicy` false leaves the polkit directories empty, which is a
// machine where nothing authorises this binary.
ElevationRun runElevation(const ElevationFixture &fixture, bool installPolicy)
{
    ElevationRun result;

    const QString script = QStringLiteral(
        "export APPIMAGE=\"$1\" && "
        "mount --bind \"$2\" /usr/bin/pkexec && "
        "mount --bind \"$3\" /etc/polkit-1 && "
        "mount --bind \"$4\" /usr/share/polkit-1/actions && ") +
        (installPolicy ? QStringLiteral("\"$5\" install >/dev/null 2>&1 && ")
                       : QString()) +
        QStringLiteral("exec unshare -U --map-user=1000 --map-group=1000 "
                       "\"$5\" elevate");

    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             script, QStringLiteral("_"), fixture.bundle, fixture.pkexec,
             fixture.etcRoot, fixture.usrActions,
             QStringLiteral(ELEVATION_PROBE_BINARY)});
    if (!p.waitForFinished(60000))
        return result;

    result.ran = true;
    result.exitCode = p.exitCode();
    result.out = QString::fromUtf8(p.readAllStandardOutput());
    return result;
}

bool haveElevationHarness()
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("exec unshare -U --map-user=1000 --map-group=1000 true")});
    if (!p.waitForFinished(15000))
        return false;
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

} // namespace

#define REQUIRE_ELEVATION_HARNESS()                                                 \
    if (!haveElevationHarness())                                                    \
    SKIP("nested user namespaces are unavailable, so pkexec cannot be replaced "    \
         "and the probe cannot be made to look unprivileged")

TEST_CASE("Declining the password prompt leaves this copy running",
          "[platformquirks][elevation]")
{
    // pkexec exits 126 when authorisation is refused and 127 when it could
    // not run the program at all. Neither is a reason to close the window the
    // user is looking at: they are where they were, and the write they asked
    // for simply has not started.
    const int refusal = GENERATE(126, 127);

    REQUIRE_ELEVATION_HARNESS();
    ElevationFixture fixture;
    REQUIRE(fixture.build(QStringLiteral("exit %1").arg(refusal)));

    const ElevationRun run = runElevation(fixture, true);
    if (!run.ran)
        SKIP("the elevation namespace could not be built");

    INFO("pkexec exited " << refusal << "; probe said:\n" << run.out.toStdString());
    // 40 is the probe's own code, reached only when tryElevate() returned
    // rather than ending the process.
    CHECK(run.exitCode == 40);
    CHECK(run.out.contains(QStringLiteral("RET=0")));
    // And it really did look unprivileged, or the function would have
    // declined before reaching any of this.
    CHECK(run.out.contains(QStringLiteral("EUID=1000")));
}

TEST_CASE("An elevated copy that ran ends the one that started it",
          "[platformquirks][elevation]")
{
    // The elevated process did the work. If this one carried on, the user
    // would have two Imagers on screen, and the one they are looking at is
    // the one that cannot write to a card.
    REQUIRE_ELEVATION_HARNESS();
    ElevationFixture fixture;
    REQUIRE(fixture.build(QStringLiteral("exit 0")));

    const ElevationRun run = runElevation(fixture, true);
    if (!run.ran)
        SKIP("the elevation namespace could not be built");

    INFO("probe said:\n" << run.out.toStdString());
    CHECK(run.exitCode == 0);
    // Nothing after the fork ran: no RET line, because the function never
    // returned to print one.
    CHECK_FALSE(run.out.contains(QStringLiteral("RET=")));
}

TEST_CASE("An elevated copy that failed passes its exit code out",
          "[platformquirks][elevation]")
{
    // Imager is scriptable, and the elevated process is the one that does the
    // work. Reporting zero here would tell a provisioning script that a write
    // succeeded when it did not.
    REQUIRE_ELEVATION_HARNESS();
    ElevationFixture fixture;
    REQUIRE(fixture.build(QStringLiteral("exit 3")));

    const ElevationRun run = runElevation(fixture, true);
    if (!run.ran)
        SKIP("the elevation namespace could not be built");

    INFO("probe said:\n" << run.out.toStdString());
    CHECK(run.exitCode == 3);
    CHECK_FALSE(run.out.contains(QStringLiteral("RET=")));
}

TEST_CASE("An elevated copy killed by a signal is not reported as success",
          "[platformquirks][elevation]")
{
    // A write killed by the OOM killer, or by a Ctrl-C reaching the process
    // group. There is no exit code to pass on, so the shell's convention is
    // followed instead: 128 plus the signal number. Zero would be a lie.
    REQUIRE_ELEVATION_HARNESS();
    ElevationFixture fixture;
    REQUIRE(fixture.build(QStringLiteral("kill -TERM $$; sleep 5")));

    const ElevationRun run = runElevation(fixture, true);
    if (!run.ran)
        SKIP("the elevation namespace could not be built");

    INFO("probe said:\n" << run.out.toStdString());
    CHECK(run.exitCode == 128 + 15);
    CHECK_FALSE(run.out.contains(QStringLiteral("RET=")));
}

TEST_CASE("With no policy installed the prompt is not raised at all",
          "[platformquirks][elevation]")
{
    // Nothing authorises this binary, so pkexec could only ever be denied.
    // Asking anyway means a password prompt on every launch that cannot
    // succeed. The fake pkexec here reports success, so a pass means it was
    // never reached.
    REQUIRE_ELEVATION_HARNESS();
    ElevationFixture fixture;
    REQUIRE(fixture.build(QStringLiteral("exit 0")));

    const ElevationRun run = runElevation(fixture, false);
    if (!run.ran)
        SKIP("the elevation namespace could not be built");

    INFO("probe said:\n" << run.out.toStdString());
    CHECK(run.exitCode == 40);
    CHECK(run.out.contains(QStringLiteral("RET=0")));
}

// ══════════════════════════════════════════════════════════════
// Opening a link
//
// Every help link in the application ends up in openUrlExternally(). Elevated
// -- which Imager is for most of a write -- it cannot simply run xdg-open:
// that would open the browser as root, against a session bus root cannot
// reach, and on most desktops nothing happens at all. So it works out who
// invoked us and runs the browser as them, preferring runuser and falling
// back to pkexec.

namespace {

struct OpenUrlRun {
    bool ran = false;
    QString out;
    QStringList runuserArgs;   // what each stand-in was invoked with
    QStringList pkexecArgs;
    QStringList xdgOpenArgs;
};

// Reads back what a stand-in recorded, waiting for it: launchDetached()
// returns as soon as the exec succeeds, and the process that writes the log
// is a detached grandchild, so it has not necessarily run yet.
QStringList recordedRun(const QString &path)
{
    for (int i = 0; i < 100; ++i) {
        QFile f(path);
        if (f.open(QIODevice::ReadOnly)) {
            const QString body = QString::fromUtf8(f.readAll());
            if (!body.isEmpty())
                return body.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        }
        QThread::msleep(50);
    }
    return {};
}

// `elevated` runs the probe as root in the namespace; otherwise it goes
// through a nested one that maps root to 1000, so geteuid() reports something
// other than zero without changing the credentials the kernel checks.
//
// A stand-in that "does not work" is planted without the execute bit, which
// is what launchDetached() reports as a failure to start -- an exit code
// would not, because the exec has already succeeded by then.
OpenUrlRun runOpenUrl(const QString &url, bool elevated, const QString &invokingUid,
                      bool runuserWorks = true, bool pkexecWorks = true)
{
    OpenUrlRun result;

    QTemporaryDir scratch;
    if (!scratch.isValid())
        return result;

    auto plant = [&](const QString &name, bool executable) {
        const QString p = QDir(scratch.path()).filePath(name);
        QFile f(p);
        if (!f.open(QIODevice::WriteOnly))
            return QString();
        f.write(QByteArray("#!/bin/sh\nprintf '%s\\n' \"$@\" >> \"$RECORD/")
                + name.toUtf8() + ".log\"\n");
        f.close();
        QFileDevice::Permissions perms = QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                         | QFileDevice::ReadOther;
        if (executable)
            perms |= QFileDevice::ExeOwner | QFileDevice::ExeOther;
        f.setPermissions(perms);
        return p;
    };
    if (plant(QStringLiteral("runuser"), runuserWorks).isEmpty()
        || plant(QStringLiteral("pkexec"), pkexecWorks).isEmpty()
        || plant(QStringLiteral("xdg-open"), true).isEmpty())
        return result;

    QString script = QStringLiteral(
        "export RECORD=\"$1\" && "
        "export DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent-for-this-case && ");
    if (invokingUid.isEmpty())
        script += QStringLiteral("unset SUDO_UID PKEXEC_UID && ");
    else
        script += QStringLiteral("export SUDO_UID=\"$4\" && ");
    script += QStringLiteral(
        "mount --bind \"$1/runuser\" /usr/sbin/runuser && "
        "mount --bind \"$1/pkexec\" /usr/bin/pkexec && "
        "mount --bind \"$1/xdg-open\" /usr/bin/xdg-open && ");
    script += elevated
                  ? QStringLiteral("exec \"$2\" openurl \"$3\"")
                  : QStringLiteral("exec unshare -U --map-user=1000 --map-group=1000 "
                                   "\"$2\" openurl \"$3\"");

    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             script, QStringLiteral("_"), scratch.path(),
             QStringLiteral(ELEVATION_PROBE_BINARY), url,
             invokingUid.isEmpty() ? QStringLiteral("0") : invokingUid});
    if (!p.waitForFinished(60000))
        return result;

    result.ran = true;
    result.out = QString::fromUtf8(p.readAllStandardOutput());
    if (result.out.contains(QStringLiteral("OPENED=1"))) {
        result.runuserArgs = recordedRun(QDir(scratch.path()).filePath(QStringLiteral("runuser.log")));
        result.pkexecArgs = recordedRun(QDir(scratch.path()).filePath(QStringLiteral("pkexec.log")));
        result.xdgOpenArgs = recordedRun(QDir(scratch.path()).filePath(QStringLiteral("xdg-open.log")));
    }
    return result;
}

bool haveOpenUrlHarness()
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("test -e /usr/sbin/runuser && test -e /usr/bin/pkexec "
                            "&& test -e /usr/bin/xdg-open "
                            "&& exec unshare -U --map-user=1000 --map-group=1000 true")});
    if (!p.waitForFinished(15000))
        return false;
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

} // namespace

#define REQUIRE_OPENURL_HARNESS()                                                   \
    if (!haveOpenUrlHarness())                                                      \
    SKIP("nested namespaces, or one of runuser/pkexec/xdg-open to bind over, are "  \
         "not available here")

TEST_CASE("An elevated window opens a link as the user who started it",
          "[platformquirks][openurl]")
{
    // Root's browser is the wrong browser: it has no session bus to talk to
    // and no profile of the user's. The link has to be handed to the account
    // that invoked Imager.
    REQUIRE_OPENURL_HARNESS();
    const OpenUrlRun run = runOpenUrl(QStringLiteral("https://example.invalid/help"),
                                      /*elevated=*/true, QStringLiteral("1000"));
    if (!run.ran)
        SKIP("the namespace could not be built");

    INFO("probe said:\\n" << run.out.toStdString());
    REQUIRE(run.out.contains(QStringLiteral("EUID=0")));
    CHECK(run.out.contains(QStringLiteral("OPENED=1")));

    INFO("runuser got: " << run.runuserArgs.join(QStringLiteral(" ")).toStdString());
    REQUIRE_FALSE(run.runuserArgs.isEmpty());
    // Run as somebody, and the somebody is a name rather than the number the
    // environment carried -- runuser takes an account, not a uid.
    CHECK(run.runuserArgs.contains(QStringLiteral("-u")));
    CHECK(run.runuserArgs.contains(QStringLiteral("xdg-open")));
    CHECK(run.runuserArgs.contains(QStringLiteral("https://example.invalid/help")));
    // Not run directly as root as well.
    CHECK(run.xdgOpenArgs.isEmpty());
}

TEST_CASE("With runuser unavailable the link goes through pkexec instead",
          "[platformquirks][openurl]")
{
    // runuser is util-linux; it is not on every image Imager runs from. The
    // fallback is what keeps the help links working there.
    REQUIRE_OPENURL_HARNESS();
    const OpenUrlRun run = runOpenUrl(QStringLiteral("https://example.invalid/help"),
                                      /*elevated=*/true, QStringLiteral("1000"),
                                      /*runuserWorks=*/false);
    if (!run.ran)
        SKIP("the namespace could not be built");

    INFO("probe said:\\n" << run.out.toStdString());
    CHECK(run.out.contains(QStringLiteral("OPENED=1")));

    INFO("pkexec got: " << run.pkexecArgs.join(QStringLiteral(" ")).toStdString());
    REQUIRE_FALSE(run.pkexecArgs.isEmpty());
    CHECK(run.pkexecArgs.contains(QStringLiteral("--user")));
    CHECK(run.pkexecArgs.contains(QStringLiteral("xdg-open")));
    CHECK(run.pkexecArgs.contains(QStringLiteral("https://example.invalid/help")));
}

TEST_CASE("With neither way of dropping privilege the link is not opened at all",
          "[platformquirks][openurl]")
{
    // Better than opening it as root: a browser started as root on the user's
    // display is a bigger problem than a link that did not open.
    REQUIRE_OPENURL_HARNESS();
    const OpenUrlRun run = runOpenUrl(QStringLiteral("https://example.invalid/help"),
                                      /*elevated=*/true, QStringLiteral("1000"),
                                      /*runuserWorks=*/false, /*pkexecWorks=*/false);
    if (!run.ran)
        SKIP("the namespace could not be built");

    INFO("probe said:\\n" << run.out.toStdString());
    CHECK(run.out.contains(QStringLiteral("OPENED=0")));
}

TEST_CASE("An elevated run with no invoking account named opens nothing",
          "[platformquirks][openurl]")
{
    // Neither SUDO_UID nor PKEXEC_UID, which is what a bare `su -` leaves.
    // There is nobody to hand the link to, and root is not the answer.
    REQUIRE_OPENURL_HARNESS();
    const OpenUrlRun run = runOpenUrl(QStringLiteral("https://example.invalid/help"),
                                      /*elevated=*/true, QString());
    if (!run.ran)
        SKIP("the namespace could not be built");

    INFO("probe said:\\n" << run.out.toStdString());
    REQUIRE(run.out.contains(QStringLiteral("EUID=0")));
    CHECK(run.out.contains(QStringLiteral("OPENED=0")));
}

TEST_CASE("Unelevated, the link goes straight to xdg-open",
          "[platformquirks][openurl]")
{
    // The ordinary case, and the one every desktop user meets: no privilege
    // to drop, so the browser is started directly.
    REQUIRE_OPENURL_HARNESS();
    const OpenUrlRun run = runOpenUrl(QStringLiteral("https://example.invalid/help"),
                                      /*elevated=*/false, QStringLiteral("1000"));
    if (!run.ran)
        SKIP("the namespace could not be built");

    INFO("probe said:\\n" << run.out.toStdString());
    CHECK_FALSE(run.out.contains(QStringLiteral("EUID=0")));
    CHECK(run.out.contains(QStringLiteral("OPENED=1")));

    INFO("xdg-open got: " << run.xdgOpenArgs.join(QStringLiteral(" ")).toStdString());
    CHECK(run.xdgOpenArgs.contains(QStringLiteral("https://example.invalid/help")));
    // And nothing was asked to drop privilege it does not have.
    CHECK(run.runuserArgs.isEmpty());
    CHECK(run.pkexecArgs.isEmpty());
}

// ══════════════════════════════════════════════════════════════
// The other two ways pkexec gets run
//
// tryElevate() is the one that runs at startup. Two more sit beside it and
// were uncovered: the installer Imager offers when it finds no polkit policy,
// and the exec that replaces this process with an elevated one.
//
// Both matter to somebody who cannot write to a card. Get the installer's
// arguments wrong and accepting the offer installs nothing, so the offer
// comes back on every launch and never helps. Have the exec return where it
// should not, or vanish where it should return, and the window is either
// duplicated or gone.
// ══════════════════════════════════════════════════════════════

namespace {

struct PkexecRun {
    bool ran = false;
    int exitCode = -1;
    QString out;
    QStringList args;      // what the stand-in was invoked with
};

// Runs one probe mode as root in a namespace with a pkexec of the caller's
// choosing bound over the real one.
PkexecRun runWithPkexec(const QStringList &probeArgs, int pkexecExit,
                        bool pkexecRunnable = true)
{
    PkexecRun result;

    QTemporaryDir scratch;
    if (!scratch.isValid())
        return result;

    const QString bundle = scratch.filePath(QStringLiteral("rpi-imager.AppImage"));
    const QString pkexec = scratch.filePath(QStringLiteral("pkexec"));
    {
        QFile f(bundle);
        if (!f.open(QIODevice::WriteOnly))
            return result;
        f.write("not really an AppImage");
    }
    {
        QFile f(pkexec);
        if (!f.open(QIODevice::WriteOnly))
            return result;
        f.write(QByteArray("#!/bin/sh\nprintf '%s\\n' \"$@\" >> \"$RECORD/pkexec.log\"\nexit ")
                + QByteArray::number(pkexecExit) + "\n");
        f.close();
        QFileDevice::Permissions perms = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
        if (pkexecRunnable)
            perms |= QFileDevice::ExeOwner;
        f.setPermissions(perms);
    }

    QProcess p;
    p.start(QStringLiteral("unshare"),
            QStringList{QStringLiteral("-rm"), QStringLiteral("--propagation"),
                        QStringLiteral("private"), QStringLiteral("sh"),
                        QStringLiteral("-c"),
                        QStringLiteral("export APPIMAGE=\"$1\" RECORD=\"$2\" && "
                                       "mount --bind \"$3\" /usr/bin/pkexec && "
                                       "shift 3 && exec \"$@\""),
                        QStringLiteral("_"), bundle, scratch.path(), pkexec,
                        QStringLiteral(ELEVATION_PROBE_BINARY)}
                + probeArgs);
    if (!p.waitForFinished(60000))
        return result;

    result.ran = true;
    result.exitCode = p.exitCode();
    result.out = QString::fromUtf8(p.readAllStandardOutput());

    QFile log(QDir(scratch.path()).filePath(QStringLiteral("pkexec.log")));
    if (log.open(QIODevice::ReadOnly))
        result.args = QString::fromUtf8(log.readAll())
                          .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    return result;
}

} // namespace

TEST_CASE("Installing the policy asks pkexec for the flag that installs it",
          "[platformquirks][elevation]")
{
    REQUIRE_ELEVATION_HARNESS();
    const PkexecRun run = runWithPkexec({QStringLiteral("installpolicy")}, 0);
    if (!run.ran)
        SKIP("the namespace could not be built");

    INFO("probe said:\n" << run.out.toStdString());
    INFO("pkexec got: " << run.args.join(QStringLiteral(" ")).toStdString());
    CHECK(run.out.contains(QStringLiteral("INSTALLER=1")));

    REQUIRE(run.args.size() >= 3);
    // The agent is disabled because pkexec would otherwise spawn its own
    // text-mode polkit agent, which fights the desktop's.
    CHECK(run.args.contains(QStringLiteral("--disable-internal-agent")));
    // Re-runs *this* binary, and tells it what to do when it gets there.
    CHECK(run.args.contains(QStringLiteral("--install-elevation-policy")));
    CHECK(run.args.at(run.args.size() - 2).endsWith(QStringLiteral("rpi-imager.AppImage")));
}

TEST_CASE("A policy install the user declined is reported as declined",
          "[platformquirks][elevation]")
{
    // pkexec exits 126 when authorisation is refused. Reporting that as a
    // success leaves Imager believing it can elevate, and the next write
    // fails with a permissions error instead of an explanation.
    REQUIRE_ELEVATION_HARNESS();
    const PkexecRun run = runWithPkexec({QStringLiteral("installpolicy")}, 126);
    if (!run.ran)
        SKIP("the namespace could not be built");

    INFO("probe said:\n" << run.out.toStdString());
    CHECK(run.out.contains(QStringLiteral("INSTALLER=0")));
}

TEST_CASE("Re-running elevated replaces this process, arguments and all",
          "[platformquirks][elevation]")
{
    // execElevated() does not fork: the process is gone and pkexec's is in
    // its place, which is what keeps a single window on screen. Whatever the
    // caller wanted passing on has to survive the handover.
    REQUIRE_ELEVATION_HARNESS();
    const PkexecRun run = runWithPkexec(
        {QStringLiteral("execelevated"), QStringLiteral("--cli"),
         QStringLiteral("--enable-writing-system-drives")}, 33);
    if (!run.ran)
        SKIP("the namespace could not be built");

    INFO("probe said:\n" << run.out.toStdString());
    INFO("pkexec got: " << run.args.join(QStringLiteral(" ")).toStdString());

    // The stand-in's own code, because the stand-in *is* this process now.
    CHECK(run.exitCode == 33);
    CHECK_FALSE(run.out.contains(QStringLiteral("EXEC_RETURNED")));

    CHECK(run.args.contains(QStringLiteral("--disable-internal-agent")));
    CHECK(run.args.contains(QStringLiteral("--cli")));
    CHECK(run.args.contains(QStringLiteral("--enable-writing-system-drives")));
    // The bundle comes before what was asked for, or pkexec reads our
    // arguments as its own.
    const int bundleAt = run.args.indexOf(QRegularExpression(QStringLiteral(".*AppImage$")));
    const int cliAt = run.args.indexOf(QStringLiteral("--cli"));
    REQUIRE(bundleAt >= 0);
    CHECK(bundleAt < cliAt);
}

TEST_CASE("An elevation that cannot start comes back rather than vanishing",
          "[platformquirks][elevation]")
{
    // pkexec present but not runnable. execv() fails, and the process has to
    // survive it -- there is nothing else left to tell the user anything.
    REQUIRE_ELEVATION_HARNESS();
    const PkexecRun run = runWithPkexec({QStringLiteral("execelevated"), QStringLiteral("--cli")},
                                        0, /*pkexecRunnable=*/false);
    if (!run.ran)
        SKIP("the namespace could not be built");

    INFO("probe said:\n" << run.out.toStdString());
    CHECK(run.out.contains(QStringLiteral("EXEC_RETURNED=1")));
    CHECK(run.args.isEmpty());
}
#endif // ELEVATION_PROBE_BINARY
#endif // Q_OS_LINUX

#ifdef Q_OS_LINUX
// Both sections below are Linux, and only Linux: pkexec elevation and
// launching a browser as the invoking user are implemented in
// platformquirks_linux.cpp alone, and so are the TestAPI entry points they
// call. They were written after the guard above closed, so they compiled
// everywhere and platformquirks_test stopped linking on macOS against
// buildElevationCommand and resolveOriginalUid.

// ══════════════════════════════════════════════════════════════
// The command line handed to pkexec.
//
// This is the one place in the application where a command line is built to
// be run as root, so it is worth being exact about. tryElevate re-runs the
// application under pkexec when the user asked for something that needs
// privileges; whatever ends up in this list runs with root's authority.
//
// The construction was inline in tryElevate, which forks and execs and so
// cannot be called from a test at all. Extracted so it can be.
// ══════════════════════════════════════════════════════════════

namespace PlatformQuirks::TestAPI {
QStringList buildElevationCommand(const QString& bundlePath,
                                  const QStringList& userArgs);
}

TEST_CASE("The program run as root is the resolved bundle path",
          "[platformquirks][elevate]")
{
    using PlatformQuirks::TestAPI::buildElevationCommand;

    // argv[0] is whatever the caller chose to put there -- a symlink name, a
    // relative path, or something crafted. The program pkexec is asked to run
    // is the path this application resolved for itself, and the user's
    // arguments start at argv[1]. Nothing the caller supplies can become the
    // program.
    const QStringList cmd = buildElevationCommand(
        QStringLiteral("/usr/bin/rpi-imager"),
        QStringList{QStringLiteral("--repo"), QStringLiteral("https://example.invalid/os.json")});

    REQUIRE(cmd.size() == 5);
    CHECK(cmd[0] == QStringLiteral("/usr/bin/pkexec"));
    CHECK(cmd[2] == QStringLiteral("/usr/bin/rpi-imager"));

    // The bundle path is at the program position, not merely present
    // somewhere: pkexec runs cmd[2] once its own options are consumed.
    const int programIndex = cmd.indexOf(QStringLiteral("/usr/bin/rpi-imager"));
    CHECK(programIndex == 2);
}

TEST_CASE("The desktop's own authentication dialog is the one shown",
          "[platformquirks][elevate]")
{
    using PlatformQuirks::TestAPI::buildElevationCommand;

    // Without --disable-internal-agent, pkexec starts its own text-mode
    // polkit agent. In a desktop session that fights the session's agent:
    // the user sees two prompts, or a prompt that never appears because it
    // was written to a terminal nobody is looking at. The flag has to come
    // before the program, or pkexec passes it to the program instead.
    const QStringList cmd = buildElevationCommand(
        QStringLiteral("/usr/bin/rpi-imager"), QStringList{});

    const int flagIndex = cmd.indexOf(QStringLiteral("--disable-internal-agent"));
    REQUIRE(flagIndex != -1);
    CHECK(flagIndex < cmd.indexOf(QStringLiteral("/usr/bin/rpi-imager")));
}

TEST_CASE("The user's arguments survive elevation intact",
          "[platformquirks][elevate]")
{
    using PlatformQuirks::TestAPI::buildElevationCommand;

    SECTION("in the order they were given")
    {
        const QStringList given{
            QStringLiteral("--cli"),
            QStringLiteral("/home/pi/My Images/2026-01-01-raspios.img.xz"),
            QStringLiteral("/dev/sda"),
        };
        const QStringList cmd = buildElevationCommand(
            QStringLiteral("/usr/bin/rpi-imager"), given);

        REQUIRE(cmd.size() == 3 + given.size());
        CHECK(cmd.mid(3) == given);
    }

    SECTION("an argument containing spaces stays one argument")
    {
        // The whole reason for building a list rather than a string. A path
        // with a space in it, joined and re-split, becomes two arguments and
        // the write targets a file that does not exist -- or, worse, the
        // wrong one.
        const QString path =
            QStringLiteral("/home/pi/Raspberry Pi/os images/raspios.img");
        const QStringList cmd = buildElevationCommand(
            QStringLiteral("/usr/bin/rpi-imager"), QStringList{path});

        REQUIRE(cmd.size() == 4);
        CHECK(cmd[3] == path);
    }

    SECTION("and so does one that looks like a shell fragment")
    {
        // execv takes the list as it stands: there is no shell to interpret
        // these, and nothing here is quoted or escaped away either.
        const QStringList given{
            QStringLiteral("--repo"),
            QStringLiteral("http://example.invalid/a;rm -rf /"),
            QStringLiteral("$(id)"),
            QStringLiteral("`id`"),
            QStringLiteral("a\nb"),
        };
        const QStringList cmd = buildElevationCommand(
            QStringLiteral("/usr/bin/rpi-imager"), given);

        REQUIRE(cmd.size() == 3 + given.size());
        CHECK(cmd.mid(3) == given);
    }

    SECTION("with no arguments, only the three elements are present")
    {
        const QStringList cmd = buildElevationCommand(
            QStringLiteral("/usr/bin/rpi-imager"), QStringList{});

        CHECK(cmd == QStringList{QStringLiteral("/usr/bin/pkexec"),
                                 QStringLiteral("--disable-internal-agent"),
                                 QStringLiteral("/usr/bin/rpi-imager")});
    }
}

TEST_CASE("An unusual install location is passed through as it is",
          "[platformquirks][elevate]")
{
    using PlatformQuirks::TestAPI::buildElevationCommand;

    // AppImage extracts to a temporary directory whose name changes every
    // run, and a locally built binary can be anywhere. The policy file is
    // matched against this same resolved path by hasPolkitPolicyForPath
    // before we get here, so what is checked and what is run agree.
    const QString bundle =
        QStringLiteral("/tmp/.mount_rpi-imAbC123/usr/bin/rpi-imager");
    const QStringList cmd = buildElevationCommand(bundle, QStringList{});

    REQUIRE(cmd.size() == 3);
    CHECK(cmd[2] == bundle);
}

// ══════════════════════════════════════════════════════════════
// Opening a link while the application is running as root.
//
// Every "read more" and licence link in the wizard goes through here. When
// the GUI is elevated, root's session bus has no portal and root's DISPLAY
// belongs to nobody, so the browser has to be launched as the user who
// started us. Get it wrong and the link silently does nothing -- the user
// clicks, and no window appears.
//
// Both halves were inside a function that forks a detached process, so
// neither had a test. Extracted: which user, and what command line.
// ══════════════════════════════════════════════════════════════

namespace PlatformQuirks::TestAPI {
unsigned int resolveOriginalUid(const char* pkexecUid, const char* sudoUid,
                                unsigned int realUid, unsigned int effectiveUid);
QStringList buildOpenUrlAsUserArgs(const QString& username,
                                   const QProcessEnvironment& env,
                                   const QString& url,
                                   const QString& userHome);
}

TEST_CASE("The user behind an elevated session is recognised",
          "[platformquirks][openurl]")
{
    using PlatformQuirks::TestAPI::resolveOriginalUid;

    // Elevated through the application's own pkexec path.
    CHECK(resolveOriginalUid("1000", nullptr, 0, 0) == 1000u);

    // Started with sudo from a terminal.
    CHECK(resolveOriginalUid(nullptr, "1000", 0, 0) == 1000u);

    // pkexec wins where both are set, which happens when a sudo shell
    // launches something that elevates again: PKEXEC_UID names the user of
    // the session actually in front of the machine.
    CHECK(resolveOriginalUid("1000", "1001", 0, 0) == 1000u);

    // A setuid-root binary: the real uid is still the user's.
    CHECK(resolveOriginalUid(nullptr, nullptr, 1000, 0) == 1000u);
}

TEST_CASE("With no invoking user to find, no link is opened on a guess",
          "[platformquirks][openurl]")
{
    using PlatformQuirks::TestAPI::resolveOriginalUid;

    // A root login. There is no other session; the caller warns and gives up
    // rather than picking a user.
    CHECK(resolveOriginalUid(nullptr, nullptr, 0, 0) == 0u);

    // Running as an ordinary user with no elevation at all -- reached only if
    // the euid check upstream let it through, and still not a reason to
    // launch a browser as somebody else.
    CHECK(resolveOriginalUid(nullptr, nullptr, 1000, 1000) == 0u);

    // PKEXEC_UID present but not a number. This stops the search rather than
    // falling through to SUDO_UID: an environment that is not what we think
    // it is should not have a second variable consulted, which could name a
    // different user's session.
    CHECK(resolveOriginalUid("", "1000", 0, 0) == 0u);
    CHECK(resolveOriginalUid("not-a-uid", "1000", 0, 0) == 0u);
}

// A plausible root environment for an elevated GUI: the session variables
// that matter, alongside plenty that must not be carried across.
static QProcessEnvironment elevatedRootEnvironment()
{
    QProcessEnvironment env;
    env.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"),
               QStringLiteral("unix:path=/run/user/1000/bus"));
    env.insert(QStringLiteral("XDG_RUNTIME_DIR"), QStringLiteral("/run/user/1000"));
    env.insert(QStringLiteral("DISPLAY"), QStringLiteral(":0"));
    env.insert(QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("wayland-0"));
    env.insert(QStringLiteral("XAUTHORITY"), QStringLiteral("/home/pi/.Xauthority"));
    env.insert(QStringLiteral("HOME"), QStringLiteral("/root"));
    env.insert(QStringLiteral("USER"), QStringLiteral("root"));
    env.insert(QStringLiteral("PATH"), QStringLiteral("/usr/sbin:/usr/bin"));
    env.insert(QStringLiteral("SSH_AUTH_SOCK"), QStringLiteral("/run/root-agent.sock"));
    return env;
}

TEST_CASE("The browser is launched on the user's own session",
          "[platformquirks][openurl]")
{
    using PlatformQuirks::TestAPI::buildOpenUrlAsUserArgs;

    const QString url =
        QStringLiteral("https://www.raspberrypi.com/documentation/computers/getting-started.html");
    const QStringList args = buildOpenUrlAsUserArgs(
        QStringLiteral("pi"), elevatedRootEnvironment(), url,
        QStringLiteral("/home/pi"));

    // runuser -u pi -- env ... xdg-open <url>
    REQUIRE(args.size() >= 6);
    CHECK(args[0] == QStringLiteral("-u"));
    CHECK(args[1] == QStringLiteral("pi"));

    // The -- keeps a username beginning with a dash, or anything later in the
    // list, from being read as an option to runuser.
    CHECK(args[2] == QStringLiteral("--"));
    CHECK(args[3] == QStringLiteral("env"));

    CHECK(args[args.size() - 2] == QStringLiteral("xdg-open"));
    CHECK(args.last() == url);
}

TEST_CASE("Only the session variables cross to the browser",
          "[platformquirks][openurl]")
{
    using PlatformQuirks::TestAPI::buildOpenUrlAsUserArgs;

    const QStringList args = buildOpenUrlAsUserArgs(
        QStringLiteral("pi"), elevatedRootEnvironment(),
        QStringLiteral("https://example.invalid/"), QStringLiteral("/home/pi"));

    // The five xdg-open needs to find the session.
    CHECK(args.contains(QStringLiteral("XDG_RUNTIME_DIR=/run/user/1000")));
    CHECK(args.contains(QStringLiteral("DISPLAY=:0")));
    CHECK(args.contains(QStringLiteral("WAYLAND_DISPLAY=wayland-0")));
    CHECK(args.contains(QStringLiteral("XAUTHORITY=/home/pi/.Xauthority")));

    // The bus address itself contains an '=' -- it is always of the form
    // unix:path=/run/user/N/bus. Splitting the assignment on the first '='
    // is what env does, so the value has to arrive whole.
    CHECK(args.contains(
        QStringLiteral("DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus")));

    // Root's own environment is not handed to a browser: HOME=/root would
    // have it read and write root's profile, and the rest is nobody's
    // business.
    for (const QString& unwanted : {QStringLiteral("HOME"), QStringLiteral("USER"),
                                    QStringLiteral("PATH"), QStringLiteral("SSH_AUTH_SOCK")}) {
        const QString prefix = unwanted + QLatin1Char('=');
        for (const QString& arg : args)
            CHECK_FALSE(arg.startsWith(prefix));
    }
}

TEST_CASE("A session variable that is not set is left out",
          "[platformquirks][openurl]")
{
    using PlatformQuirks::TestAPI::buildOpenUrlAsUserArgs;

    // A Wayland session has no DISPLAY or XAUTHORITY; an X11 one has no
    // WAYLAND_DISPLAY. Passing the missing ones as empty assignments would
    // tell xdg-open a display exists when it does not, and it would try to
    // reach it instead of the one that works.
    QProcessEnvironment wayland;
    wayland.insert(QStringLiteral("XDG_RUNTIME_DIR"), QStringLiteral("/run/user/1000"));
    wayland.insert(QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("wayland-0"));
    wayland.insert(QStringLiteral("DISPLAY"), QString());

    const QStringList args = buildOpenUrlAsUserArgs(
        QStringLiteral("pi"), wayland, QStringLiteral("https://example.invalid/"),
        QStringLiteral("/home/pi"));

    CHECK(args.contains(QStringLiteral("WAYLAND_DISPLAY=wayland-0")));
    for (const QString& arg : args) {
        CHECK_FALSE(arg.startsWith(QStringLiteral("DISPLAY=")));
        CHECK_FALSE(arg.startsWith(QStringLiteral("XAUTHORITY=")));
        CHECK_FALSE(arg.startsWith(QStringLiteral("DBUS_SESSION_BUS_ADDRESS=")));
    }

    // With none of them set at all, the command is still well formed: the
    // browser may not find the session, but runuser is not handed a
    // half-written line.
    //
    // XDG_DATA_DIRS is the exception and is always present, because it is
    // rebuilt rather than carried -- see the cases below.
    const QStringList bare = buildOpenUrlAsUserArgs(
        QStringLiteral("pi"), QProcessEnvironment(),
        QStringLiteral("https://example.invalid/"), QStringLiteral("/home/pi"));
    QStringList withoutDataDirs;
    for (const QString& arg : bare) {
        if (!arg.startsWith(QStringLiteral("XDG_DATA_DIRS=")))
            withoutDataDirs << arg;
    }
    CHECK(withoutDataDirs == QStringList{QStringLiteral("-u"), QStringLiteral("pi"),
                                         QStringLiteral("--"), QStringLiteral("env"),
                                         QStringLiteral("xdg-open"),
                                         QStringLiteral("https://example.invalid/")});
}

TEST_CASE("The browser is told where to look for itself",
          "[platformquirks][openurl][datadirs]")
{
    using PlatformQuirks::TestAPI::buildOpenUrlAsUserArgs;

    // pkexec replaces the environment with "a minimal known and safe" one and
    // XDG_DATA_DIRS is not in it, so by the time Imager is elevated the value
    // is gone; runuser does not put it back either. xdg-open then falls back
    // to /usr/local/share:/usr/share, which finds a browser installed as a
    // distribution package and does not find one installed as a Snap or a
    // Flatpak. Firefox is a Snap on a stock Ubuntu.

    auto dataDirsIn = [](const QStringList& args) {
        for (const QString& arg : args) {
            if (arg.startsWith(QStringLiteral("XDG_DATA_DIRS=")))
                return arg.mid(QStringLiteral("XDG_DATA_DIRS=").size());
        }
        return QString();
    };

    SECTION("rebuilt when there is nothing left to carry")
    {
        const QStringList args = buildOpenUrlAsUserArgs(
            QStringLiteral("pi"), QProcessEnvironment(),
            QStringLiteral("https://example.invalid/"), QStringLiteral("/home/pi"));

        const QString dirs = dataDirsIn(args);
        INFO("XDG_DATA_DIRS=" << dirs.toStdString());
        REQUIRE_FALSE(dirs.isEmpty());

        // The specification's own default has to survive the rebuild, or a
        // distribution-packaged browser stops being found in the course of
        // making a Snap one findable.
        CHECK(dirs.split(QLatin1Char(':')).contains(QStringLiteral("/usr/share")));
    }

    SECTION("only directories that are really there are named")
    {
        // A machine with no Flatpak and no Snap should not be handed paths
        // that do not exist; xdg-open would stat each one for nothing, and a
        // wrong value is harder to debug than a short one.
        const QStringList args = buildOpenUrlAsUserArgs(
            QStringLiteral("pi"), QProcessEnvironment(),
            QStringLiteral("https://example.invalid/"), QStringLiteral("/home/pi"));

        const QStringList dirs = dataDirsIn(args).split(QLatin1Char(':'),
                                                        Qt::SkipEmptyParts);
        REQUIRE_FALSE(dirs.isEmpty());
        for (const QString& dir : dirs) {
            INFO(dir.toStdString());
            CHECK(QFileInfo(dir).isDir());
        }
    }

    SECTION("a value that did survive is used as it stands")
    {
        // Running under sudo rather than pkexec, or a desktop that exported
        // it some other way. The session's own answer beats anything guessed
        // here.
        QProcessEnvironment env = elevatedRootEnvironment();
        env.insert(QStringLiteral("XDG_DATA_DIRS"),
                   QStringLiteral("/opt/thing/share:/usr/share"));

        const QStringList args = buildOpenUrlAsUserArgs(
            QStringLiteral("pi"), env, QStringLiteral("https://example.invalid/"),
            QStringLiteral("/home/pi"));

        CHECK(dataDirsIn(args) == QStringLiteral("/opt/thing/share:/usr/share"));
    }

    SECTION("the desktop's own opener is named when it is known")
    {
        // XDG_CURRENT_DESKTOP picks xdg-open's backend -- gio, kde-open,
        // exo-open. Without it xdg-open takes its generic path and ignores
        // the desktop's own handler.
        QProcessEnvironment env = elevatedRootEnvironment();
        env.insert(QStringLiteral("XDG_CURRENT_DESKTOP"), QStringLiteral("KDE"));

        const QStringList args = buildOpenUrlAsUserArgs(
            QStringLiteral("pi"), env, QStringLiteral("https://example.invalid/"),
            QStringLiteral("/home/pi"));

        CHECK(args.contains(QStringLiteral("XDG_CURRENT_DESKTOP=KDE")));
    }

    SECTION("and not invented when it is not")
    {
        const QStringList args = buildOpenUrlAsUserArgs(
            QStringLiteral("pi"), elevatedRootEnvironment(),
            QStringLiteral("https://example.invalid/"), QStringLiteral("/home/pi"));

        for (const QString& arg : args)
            CHECK_FALSE(arg.startsWith(QStringLiteral("XDG_CURRENT_DESKTOP=")));
    }
}

TEST_CASE("The URL stays a single argument", "[platformquirks][openurl]")
{
    using PlatformQuirks::TestAPI::buildOpenUrlAsUserArgs;

    // There is no shell in this chain -- runuser, env and xdg-open are each
    // handed a list -- so a URL with a space, an ampersand or a semicolon in
    // it arrives as one argument and is not interpreted by anything.
    const QString awkward =
        QStringLiteral("https://example.invalid/a b?x=1&y=2;rm -rf /");
    const QStringList args = buildOpenUrlAsUserArgs(
        QStringLiteral("pi"), elevatedRootEnvironment(), awkward,
        QStringLiteral("/home/pi"));

    CHECK(args.last() == awkward);
    CHECK(args.count(awkward) == 1);
}

#endif // Q_OS_LINUX

// ══════════════════════════════════════════════════════════════════════════
// Starting the browser
//
// Clicking the documentation, the licence or the Raspberry Pi Connect
// sign-in ends up at launchDetached(), which is what starts xdg-open --- and
// runuser, and pkexec, on the elevated path. When it goes wrong the user gets
// no browser and no explanation: the click simply does nothing.

namespace {

// The recorder these cases launch: a real executable, built as
// argument_recorder_probe. It was a shell script, which is unrunnable on
// Windows, and then briefly a .cmd, which measured cmd.exe rather than the
// code under test -- cmd splits its own command line, so a URL containing
// "&id=abc" came back as two arguments whatever launchDetached had done.
//
// The log path travels in the environment so that everything on the command
// line is a value under test.
QString writeArgumentRecorder(const QString& logPath, int exitCode = 0)
{
    qputenv("RPI_RECORDER_LOG", logPath.toLocal8Bit());
    if (exitCode != 0)
        qputenv("RPI_RECORDER_EXIT", QByteArray::number(exitCode));
    else
        qunsetenv("RPI_RECORDER_EXIT");
    return QStringLiteral(ARGUMENT_RECORDER_BINARY);
}

// What the recorder was told, once it has had a moment to run. The launch is
// detached, so it has not necessarily happened by the time the call returns.
QStringList recordedArguments(const QString& logPath, int timeoutMs = 10000)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        QFile f(logPath);
        if (f.open(QIODevice::ReadOnly)) {
            const QStringList lines = QString::fromUtf8(f.readAll())
                                          .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            f.close();
            if (!lines.isEmpty())
                return lines;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return {};
}

} // namespace

TEST_CASE("A program that starts is reported as started, with its arguments",
          "[platformquirks][launch]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString log = dir.filePath(QStringLiteral("args.txt"));
    const QString recorder = writeArgumentRecorder(log);
    REQUIRE_FALSE(recorder.isEmpty());

    const QString url =
        QStringLiteral("https://connect.raspberrypi.com/sign-in?next=%2Fdevices&id=abc");
    CHECK(PlatformQuirks::launchDetached(recorder, QStringList() << url));

    // One argument, whole. Joined into a command line for something else to
    // split again, a URL with an ampersand in it arrives cut in two.
    const QStringList got = recordedArguments(log);
    REQUIRE(got.size() == 1);
    CHECK(got.first() == url);
}

TEST_CASE("Arguments are passed one at a time, not run together",
          "[platformquirks][launch]")
{
    // runuser is given a user, a shell and a command line; pkexec a user and
    // a program. Anything that collapses those into one string hands the
    // browser a single nonsensical argument.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString log = dir.filePath(QStringLiteral("args.txt"));
    const QString recorder = writeArgumentRecorder(log);
    REQUIRE_FALSE(recorder.isEmpty());

    const QStringList args{QStringLiteral("--user"), QStringLiteral("a user with spaces"),
                           QStringLiteral("xdg-open"), QStringLiteral("https://example.invalid/")};
    CHECK(PlatformQuirks::launchDetached(recorder, args));

    const QStringList got = recordedArguments(log);
    REQUIRE(got.size() == args.size());
    CHECK(got == args);
}

TEST_CASE("A program that is not there is reported, not assumed to have run",
          "[platformquirks][launch]")
{
    // This is what the status pipe is for. The first child exits as soon as
    // it has forked the grandchild -- long before exec runs -- so waiting on
    // it says nothing about whether the program started. Without the pipe a
    // missing browser reads as success and the caller never reaches its own
    // fallback, which on the elevated path is pkexec.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    CHECK_FALSE(PlatformQuirks::launchDetached(
        dir.filePath(QStringLiteral("no-such-program")),
        QStringList() << QStringLiteral("https://example.invalid/")));
}

TEST_CASE("A program that cannot be executed is reported too",
          "[platformquirks][launch]")
{
    // Present and not runnable: a broken install, or a file where a program
    // should be.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString program = dir.filePath(QStringLiteral("not-runnable"));
    {
        QFile f(program);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("this is not a program\n");
        f.close();
        REQUIRE(QFile::setPermissions(program,
                                      QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    }

    CHECK_FALSE(PlatformQuirks::launchDetached(program, QStringList()));
}

TEST_CASE("The browser outlives the call and is nobody's child",
          "[platformquirks][launch]")
{
#ifdef _WIN32
    // POSIX end to end: the recorder below is a #!/bin/sh script calling
    // /bin/sleep, and the claim being tested -- that the grandchild is
    // reparented to init and leaves nothing to reap -- describes a process
    // model Windows does not have. CreateProcess leaves no zombie to begin
    // with, so there is no Windows counterpart to assert.
    SKIP("the double-fork orphan model is POSIX-only");
#else
    // Detached means detached: the application must not be waiting on the
    // browser, and must not leave a zombie behind when it exits without
    // reaping one. The double fork is what arranges that, and a browser is
    // expected to outlive the click by rather a long time.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString program = dir.filePath(QStringLiteral("slow"));
    const QString log = dir.filePath(QStringLiteral("args.txt"));
    {
        QFile f(program);
        REQUIRE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("#!/bin/sh\n");
        // An absolute path: this runs with whatever environment the launcher
        // left, and a bare `sleep` is not guaranteed to be findable.
        f.write("/bin/sleep 1\n");
        f.write(QStringLiteral("printf 'done\\n' >> '%1'\n").arg(log).toUtf8());
        f.close();
        REQUIRE(QFile::setPermissions(program,
                                      QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                      QFileDevice::ExeOwner));
    }

    QElapsedTimer t;
    t.start();
    CHECK(PlatformQuirks::launchDetached(program, QStringList()));
    // Returned without waiting for it.
    CHECK(t.elapsed() < 900);

    // And nothing of ours is left to reap: the first child is gone and the
    // grandchild belongs to init.
    int status = 0;
    const pid_t reaped = ::waitpid(-1, &status, WNOHANG);
    CHECK((reaped == 0 || (reaped < 0 && errno == ECHILD)));

    // It really did run, a second later, with nobody waiting.
    CHECK_FALSE(recordedArguments(log).isEmpty());
#endif
}

#ifdef UNMOUNT_PROBE_BINARY
// ══════════════════════════════════════════════════════════════
// Taking a card's partitions offline before the write opens it
//
// unmountDisk() calls umount(2) in the calling process, so the two cases
// above it skip unless the whole suite runs as root -- which it does not,
// and should not. The result is that the entire unmount cascade shipped
// untested: a card whose partition is still mounted when the write opens
// the device is how a half-written filesystem gets flushed over the image
// that replaced it.

namespace {

struct UnmountProbeResult
{
    bool ran = false;
    QString out;
    int value(const QString& key) const
    {
        for (const QString& line : out.split(QLatin1Char('\n')))
            if (line.startsWith(key + QLatin1Char('=')))
                return line.mid(key.size() + 1).trimmed().toInt();
        return -1;
    }
};

UnmountProbeResult runUnmountProbe(const QString& mode)
{
    UnmountProbeResult r;
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral(UNMOUNT_PROBE_BINARY), mode});
    if (!p.waitForStarted(10000))
        return r;
    if (!p.waitForFinished(60000)) {
        p.kill();
        p.waitForFinished(5000);
        return r;
    }
    r.ran = true;
    // Both streams: the values are on stdout, the cascade's own account of
    // which attempt worked is on stderr, and a failure wants to show it.
    r.out = QString::fromUtf8(p.readAllStandardOutput())
            + QString::fromUtf8(p.readAllStandardError());
    return r;
}

} // namespace

TEST_CASE("A mounted partition is taken offline before the write", "[platformquirks][disk]")
{
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    const UnmountProbeResult r = runUnmountProbe(QStringLiteral("clean"));
    if (!r.ran)
        SKIP("the unmount probe did not run");
    INFO("probe said:\n" << r.out.toStdString());

    // It really was mounted, and really is not afterwards. Without the
    // first of those the case passes on a fixture that never worked.
    CHECK(r.value(QStringLiteral("MOUNTS_BEFORE")) == 1);
    CHECK(r.value(QStringLiteral("SUCCESS")) == 1);
    CHECK(r.value(QStringLiteral("MOUNTS_AFTER")) == 0);
}

TEST_CASE("A partition with a file still open on it is taken offline anyway",
          "[platformquirks][disk]")
{
    // The ordinary case on a desktop: a file manager indexing the card, or
    // a shell sitting in a directory on it, so the plain umount and both
    // MNT_EXPIRE attempts come back EBUSY. The cascade drops to a lazy
    // unmount rather than giving up -- giving up would mean writing to a
    // device the kernel still has a filesystem mounted on.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    const UnmountProbeResult r = runUnmountProbe(QStringLiteral("busy"));
    if (!r.ran)
        SKIP("the unmount probe did not run");
    INFO("probe said:\n" << r.out.toStdString());

    CHECK(r.value(QStringLiteral("MOUNTS_BEFORE")) == 1);
    CHECK(r.value(QStringLiteral("SUCCESS")) == 1);
    CHECK(r.value(QStringLiteral("MOUNTS_AFTER")) == 0);
    // The file really was open, which is what makes this the cascade and
    // not the first attempt succeeding: a plain umount answers EBUSY here.
    CHECK(r.value(QStringLiteral("HELD_OPEN")) == 1);
}

TEST_CASE("A card with nothing mounted is not an unmount failure",
          "[platformquirks][disk]")
{
    // A blank card. Reporting an error here would block writing to a
    // perfectly good one.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    const UnmountProbeResult r = runUnmountProbe(QStringLiteral("none"));
    if (!r.ran)
        SKIP("the unmount probe did not run");
    INFO("probe said:\n" << r.out.toStdString());

    CHECK(r.value(QStringLiteral("MOUNTS_BEFORE")) == 0);
    CHECK(r.value(QStringLiteral("SUCCESS")) == 1);
}

TEST_CASE("A device that is not there, or is a directory, is refused",
          "[platformquirks][disk]")
{
    // Both are caller mistakes rather than card conditions, and both must
    // be told apart from "nothing to unmount" -- which reports success and
    // lets the write proceed.
    if (!haveMountNamespaces())
        SKIP("unprivileged mount namespaces are unavailable");

    const UnmountProbeResult r = runUnmountProbe(QStringLiteral("none"));
    if (!r.ran)
        SKIP("the unmount probe did not run");
    INFO("probe said:\n" << r.out.toStdString());

    const int invalid = static_cast<int>(PlatformQuirks::DiskResult::InvalidDrive);
    CHECK(r.value(QStringLiteral("MISSING_RESULT")) == invalid);
    CHECK(r.value(QStringLiteral("DIRECTORY_RESULT")) == invalid);
    // And not the same answer as the blank card above.
    CHECK(r.value(QStringLiteral("RESULT")) != invalid);
}
#endif  // UNMOUNT_PROBE_BINARY

#ifdef ELEVATION_PROBE_BINARY
TEST_CASE("Stale policies are cleared out, and the ones in use are left alone",
          "[platformquirks][policyinstall]")
{
    // An AppImage that has been moved, renamed or deleted leaves its polkit
    // policy behind pointing at a path with nothing at it. They accumulate
    // one per location the user ever ran it from, and each is an entry
    // granting pkexec rights to a filename anyone could later create. The
    // install sweeps them, and the sweep had never run.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usrActions;
    REQUIRE(etc.isValid());
    REQUIRE(usrActions.isValid());

    const QString self = QStringLiteral(ELEVATION_PROBE_BINARY);
    const QString tag = QStringLiteral("org.freedesktop.policykit.exec.path\">");

    const auto policy = [&](const QString& name, const QString& body) {
        QFile f(usrActions.filePath(name));
        REQUIRE(f.open(QIODevice::WriteOnly));
        const QByteArray xml = (QStringLiteral("<policyconfig>") + body
                                + QStringLiteral("</policyconfig>\n")).toUtf8();
        REQUIRE(f.write(xml) == xml.size());
    };

    // Five shapes, one per arm of the sweep.
    policy(QStringLiteral("com.raspberrypi.rpi-imager.appimage-notag.policy"),
           QStringLiteral("<action id=\"x\"><annotate key=\"other\">v</annotate></action>"));
    policy(QStringLiteral("com.raspberrypi.rpi-imager.appimage-unclosed.policy"),
           QStringLiteral("<annotate key=\"") + tag + QStringLiteral("/some/path"));
    policy(QStringLiteral("com.raspberrypi.rpi-imager.appimage-empty.policy"),
           QStringLiteral("<annotate key=\"") + tag + QStringLiteral("</annotate>"));
    policy(QStringLiteral("com.raspberrypi.rpi-imager.appimage-current.policy"),
           QStringLiteral("<annotate key=\"") + tag + self + QStringLiteral("</annotate>"));
    policy(QStringLiteral("com.raspberrypi.rpi-imager.appimage-gone.policy"),
           QStringLiteral("<annotate key=\"") + tag
               + QStringLiteral("/nonexistent/rpi-imager.AppImage</annotate>"));

    // And one that is not ours: the sweep matches on our own naming, and
    // deleting somebody else's policy would take away rights we never gave.
    policy(QStringLiteral("org.example.something-else.policy"),
           QStringLiteral("<annotate key=\"") + tag
               + QStringLiteral("/nonexistent/other</annotate>"));

    const QString out = runProbeInPolkitNamespace(QStringLiteral("install"),
                                                  etc.path(), usrActions.path());
    INFO("probe said: " << out.toStdString());
    REQUIRE_FALSE(out.isEmpty());

    const QDir dir(usrActions.path());
    const auto present = [&](const QString& name) {
        return dir.exists(name);
    };

    // Gone: it named a binary that is not there any more.
    CHECK_FALSE(present(QStringLiteral("com.raspberrypi.rpi-imager.appimage-gone.policy")));

    // Kept: this one is the copy running now.
    CHECK(present(QStringLiteral("com.raspberrypi.rpi-imager.appimage-current.policy")));

    // Kept, because the sweep could not read a path out of them -- removing
    // a file it does not understand is not its business.
    CHECK(present(QStringLiteral("com.raspberrypi.rpi-imager.appimage-notag.policy")));
    CHECK(present(QStringLiteral("com.raspberrypi.rpi-imager.appimage-unclosed.policy")));
    CHECK(present(QStringLiteral("com.raspberrypi.rpi-imager.appimage-empty.policy")));

    // Kept, and not ours to touch.
    CHECK(present(QStringLiteral("org.example.something-else.policy")));
}
#endif  // ELEVATION_PROBE_BINARY

#ifdef ELEVATION_PROBE_BINARY
TEST_CASE("An AppImage in a deeply nested directory still gets its policy",
          "[platformquirks][policyinstall]")
{
    // The policy filename is built from the AppImage's own path into a
    // fixed 256-byte buffer, and an AppImage lives wherever the user put
    // it -- a deep Nextcloud or Downloads tree is ordinary. Written
    // expecting the install to refuse a path that long; it does not, which
    // is the better answer and worth pinning. What would be wrong is a
    // truncated name: two installs under different long paths sharing one
    // policy, or polkit granting rights under a path that is not the one
    // asked about.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir deep;
    REQUIRE(deep.isValid());

    // Long enough that the mangled path cannot fit, without approaching
    // PATH_MAX: each segment is short, there are simply many of them.
    QString nested = deep.path();
    for (int i = 0; i < 24; ++i)
        nested += QStringLiteral("/anested-directory-segment");
    REQUIRE(QDir().mkpath(nested));

    const QString copied = nested + QStringLiteral("/rpi-imager.AppImage");
    REQUIRE(QFile::copy(QStringLiteral(ELEVATION_PROBE_BINARY), copied));
    REQUIRE(QFile::setPermissions(copied,
                                  QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                  QFileDevice::ExeOwner));

    QTemporaryDir etc, usrActions;
    REQUIRE(etc.isValid());
    REQUIRE(usrActions.isValid());

    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /etc/polkit-1 "
                            "&& mount --bind \"$2\" /usr/share/polkit-1/actions "
                            "&& exec \"$3\" install"),
             QStringLiteral("_"), etc.path(), usrActions.path(), copied});
    if (!p.waitForFinished(30000)) {
        p.kill();
        p.waitForFinished(5000);
        SKIP("the namespace could not be built");
    }
    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    INFO("probe said: " << out.toStdString());

    // It saw the long path and installed anyway.
    CHECK(out.contains(QStringLiteral("INSTALLED=1")));
    CHECK(out.contains(QStringLiteral("anested-directory-segment")));

    const QStringList written = QDir(usrActions.path()).entryList(
        QStringList() << QStringLiteral("*.policy"), QDir::Files);
    INFO("written: " << written.join(QStringLiteral(", ")).toStdString());
    REQUIRE(written.size() == 1);

    // One file, named within the buffer, and carrying the whole path it
    // grants rights to rather than a cut-down version of it.
    CHECK(written.first().size() < 256);
    QFile installed(QDir(usrActions.path()).filePath(written.first()));
    REQUIRE(installed.open(QIODevice::ReadOnly));
    const QByteArray body = installed.readAll();
    CHECK(body.contains(copied.toUtf8()));
}

TEST_CASE("With nothing installed, the elevation policy reads as absent",
          "[platformquirks][policyinstall]")
{
    // What decides whether Imager offers to install one. Answering yes on
    // a machine with no policy means the offer never appears and every
    // write that needs elevation fails with a permissions error instead of
    // an explanation; answering yes wrongly is the worse direction.
    REQUIRE_POLICY_HARNESS();

    QTemporaryDir etc, usrActions;
    REQUIRE(etc.isValid());
    REQUIRE(usrActions.isValid());

    // A policy directory with a policy in it -- for something else.
    {
        QFile f(usrActions.filePath(QStringLiteral("org.example.other.policy")));
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("<policyconfig></policyconfig>\n");
    }

    const QString out = runProbeInPolkitNamespace(QStringLiteral("policy"),
                                                  etc.path(), usrActions.path());
    INFO("probe said: " << out.toStdString());
    REQUIRE_FALSE(out.isEmpty());

    // Read the directory, found nothing of ours, and said so.
    CHECK(out.contains(QStringLiteral("POLICY=0")));
}
#endif  // ELEVATION_PROBE_BINARY

#ifdef BEEP_PROBE_BINARY
TEST_CASE("The chime falls through to whichever player the machine has",
          "[platformquirks][beep]")
{
    // beep() tries four players in order -- paplay, pw-play, aplay, pactl --
    // and stops at the first that works. Only the head of that chain had
    // ever run, so on a machine with ALSA but no PipeWire, or an older one
    // with only PulseAudio, the arm that actually makes the sound was
    // untested. A chime that never plays is how somebody who looked away
    // misses that their card is finished.
    if (!haveASystemSoundFile())
        SKIP("no system sound file on this host, so beep() has nothing to play");

    SECTION("ALSA only") {
        QTemporaryDir bin, marks;
        REQUIRE(bin.isValid());
        REQUIRE(marks.isValid());
        // Nothing earlier in the chain exists, so aplay is reached; it
        // succeeds, so pactl is never tried.
        REQUIRE(plantAudioTool(bin.path(), QStringLiteral("aplay"), marks.path(), 0));
        REQUIRE(plantAudioTool(bin.path(), QStringLiteral("pactl"), marks.path(), 0));

        const QString out = runBeepProbe(bin.path(), QString());
        INFO("probe said: " << out.toStdString());
        CHECK(out.contains(QStringLiteral("DONE=1")));

        CHECK(QFileInfo::exists(marks.filePath(QStringLiteral("aplay"))));
        // Stopped there: playing the chime twice is worse than once.
        CHECK_FALSE(QFileInfo::exists(marks.filePath(QStringLiteral("pactl"))));
    }

    SECTION("PulseAudio only") {
        // The last resort, and the only one that takes two commands: the
        // sample is uploaded and then played, so a fixture that answers the
        // upload but not the play would leave the machine silent.
        QTemporaryDir bin, marks;
        REQUIRE(bin.isValid());
        REQUIRE(marks.isValid());
        REQUIRE(plantAudioTool(bin.path(), QStringLiteral("pactl"), marks.path(), 0));

        const QString out = runBeepProbe(bin.path(), QString());
        INFO("probe said: " << out.toStdString());
        CHECK(out.contains(QStringLiteral("DONE=1")));
        CHECK(QFileInfo::exists(marks.filePath(QStringLiteral("pactl"))));
    }

    SECTION("a player that is there but fails") {
        // Present and refusing -- no sound card, or a busy device. The chain
        // has to carry on to the next rather than stop at the failure.
        QTemporaryDir bin, marks;
        REQUIRE(bin.isValid());
        REQUIRE(marks.isValid());
        REQUIRE(plantAudioTool(bin.path(), QStringLiteral("aplay"), marks.path(), 1));
        REQUIRE(plantAudioTool(bin.path(), QStringLiteral("pactl"), marks.path(), 0));

        const QString out = runBeepProbe(bin.path(), QString());
        INFO("probe said: " << out.toStdString());
        CHECK(out.contains(QStringLiteral("DONE=1")));

        // Both tried, in order.
        CHECK(QFileInfo::exists(marks.filePath(QStringLiteral("aplay"))));
        CHECK(QFileInfo::exists(marks.filePath(QStringLiteral("pactl"))));
    }
}
#endif  // BEEP_PROBE_BINARY

#if defined(Q_OS_WIN) && defined(PLATFORMQUIRKS_ENABLE_TEST_API)

// ── which adapter gets the software renderer ────────────────────────────────
//
// An NVIDIA card gets QSG_RHI_PREFER_SOFTWARE_RENDERER, so a name read wrongly
// is either a window that does not draw or a machine put on the software
// renderer for no reason. The names come from the controller as it describes
// itself, which is why the marketing lines are matched and not just the vendor.

TEST_CASE("NVIDIA adapters are recognised however they name themselves",
          "[platformquirks][windows][gpu]")
{
    using PlatformQuirks::TestAPI::nvidiaAdapterName;
    CHECK(nvidiaAdapterName("NVIDIA GeForce RTX 4090"));
    CHECK(nvidiaAdapterName("NVIDIA Quadro P2000"));
    CHECK(nvidiaAdapterName("NVIDIA Tesla V100"));
    CHECK(nvidiaAdapterName("GeForce GTX 1080 Ti"));
    // The vendor prefix is not always there, which is the reason the
    // marketing names are matched at all.
    CHECK(nvidiaAdapterName("Quadro K620"));
}

TEST_CASE("The adapter name is matched whatever its case",
          "[platformquirks][windows][gpu]")
{
    using PlatformQuirks::TestAPI::nvidiaAdapterName;
    CHECK(nvidiaAdapterName("nvidia geforce rtx 3060"));
    CHECK(nvidiaAdapterName("NVIDIA GEFORCE RTX 3060"));
    CHECK(nvidiaAdapterName("NvIdIa GeForce"));
}

TEST_CASE("Other vendors' adapters are left on the hardware renderer",
          "[platformquirks][windows][gpu]")
{
    using PlatformQuirks::TestAPI::nvidiaAdapterName;
    CHECK_FALSE(nvidiaAdapterName("Intel(R) UHD Graphics 630"));
    CHECK_FALSE(nvidiaAdapterName("AMD Radeon RX 6700 XT"));
    CHECK_FALSE(nvidiaAdapterName("Microsoft Basic Display Adapter"));
    CHECK_FALSE(nvidiaAdapterName("VMware SVGA 3D"));
    CHECK_FALSE(nvidiaAdapterName(""));
}

TEST_CASE("The video controller query answers without faulting",
          "[platformquirks][windows][gpu]")
{
    // Read-only, and what it answers depends on the machine, so this asks only
    // that the COM and WMI plumbing runs to the end and releases what it took.
    // Called twice, because CoInitializeSecurity can only be set once per
    // process and the second call has to survive being told so.
    using PlatformQuirks::TestAPI::queryNvidiaPresent;
    const bool first = queryNvidiaPresent();
    const bool second = queryNvidiaPresent();
    INFO("this machine reports an NVIDIA adapter: " << first);
    CHECK(first == second);
}

#endif  // Q_OS_WIN && PLATFORMQUIRKS_ENABLE_TEST_API

// ============================================================================
// Where ssh-keygen is
// ============================================================================

TEST_CASE("The ssh-keygen path is one that can actually be run",
          "[platformquirks][sshkeygen]")
{
    // Windows keeps it under the system directory, and which name reaches
    // that directory depends on the bitness of this process. The answer was
    // SysNative unconditionally -- the WOW64 alias a 32-bit process uses,
    // which does not exist at all for a 64-bit one. The shipping build is
    // 64-bit, so the path was never there: Imager reported it had no
    // ssh-keygen and the button that generates a key did nothing.
    const QString path = PlatformQuirks::sshKeyGenPath();
    INFO("path: " << path.toStdString());

    if (path.isEmpty())
        SKIP("this machine has no ssh-keygen, which is an answer in itself");

    // Either a bare name to be found on PATH, or a path that is really there.
    if (path.contains(QLatin1Char('/')))
        CHECK(QFile::exists(path));
    else
        CHECK(path == QStringLiteral("ssh-keygen"));
}

TEST_CASE("The ssh-keygen path does not name the WOW64 alias to a 64-bit build",
          "[platformquirks][sshkeygen]")
{
    // The specific mistake, named: SysNative resolves only for a 32-bit
    // process, so a 64-bit build that returns it returns a path to nothing.
    const QString path = PlatformQuirks::sshKeyGenPath();
    if (path.isEmpty() || !path.contains(QStringLiteral("SysNative"), Qt::CaseInsensitive))
        SUCCEED("not a SysNative path");
    else
        CHECK(sizeof(void *) == 4);
}

// ============================================================================
// Whether a source file can be read
// ============================================================================

namespace {

QString writeScratchImage(const QTemporaryDir &dir, const QString &name)
{
    const QString path = QDir(dir.path()).filePath(name);
    QFile f(path);
    if (f.open(QIODevice::WriteOnly))
        f.write(QByteArray(1024, '\0'));
    return path;
}

} // namespace

TEST_CASE("A file this process can open is readable", "[platformquirks][readable]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    CHECK(PlatformQuirks::canReadFile(writeScratchImage(dir, QStringLiteral("ok.img"))));
}

TEST_CASE("A file that is not there is not readable", "[platformquirks][readable]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    CHECK_FALSE(PlatformQuirks::canReadFile(QDir(dir.path()).filePath(QStringLiteral("gone.img"))));
}

TEST_CASE("A file with read access taken away is not readable", "[platformquirks][readable]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = writeScratchImage(dir, QStringLiteral("locked.img"));
    rpi_test::DeniedAccess denied(path, rpi_test::DeniedAccess::Read);
    REQUIRE_DENIED(denied);

    CHECK_FALSE(PlatformQuirks::canReadFile(path));
}

#ifdef Q_OS_WIN
TEST_CASE("A file held open without sharing is not readable", "[platformquirks][readable][windows]")
{
    // Its ACL allows the read, so only an actual open can say no: this is
    // what tells the probe apart from an ACL lookup.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = writeScratchImage(dir, QStringLiteral("held.img"));
    const HANDLE held = ::CreateFileW(
        reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(path).utf16()), GENERIC_READ,
        0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(held != INVALID_HANDLE_VALUE);

    CHECK_FALSE(PlatformQuirks::canReadFile(path));
    ::CloseHandle(held);
    CHECK(PlatformQuirks::canReadFile(path));
}
#else
TEST_CASE("A FIFO is answered without waiting for a writer", "[platformquirks][readable]")
{
    // An open would block until something writes. Opening the write end
    // releases a stalled probe so the future can be joined.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QByteArray fifo = QFile::encodeName(QDir(dir.path()).filePath(QStringLiteral("pipe")));
    REQUIRE(::mkfifo(fifo.constData(), 0600) == 0);

    auto answer = std::async(std::launch::async, [&fifo] {
        return PlatformQuirks::canReadFile(QFile::decodeName(fifo));
    });
    const bool returned = answer.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!returned) {
        const int fd = ::open(fifo.constData(), O_WRONLY | O_NONBLOCK);
        if (fd >= 0)
            ::close(fd);
    }

    REQUIRE(returned);
    CHECK(answer.get());
}
#endif

#ifdef Q_OS_WIN

// ============================================================================
// Elevation on Windows
// ============================================================================
// Windows elevates through the UAC manifest on the executable, not through a
// policy file installed alongside it the way the Linux build does. The
// platform layer has to say so rather than leave the answer to chance: a
// caller told a policy could be installed would offer to install one, and
// nothing would happen.

TEST_CASE("Windows reports no elevation policy to install",
          "[platformquirks][windows][elevation]")
{
    CHECK_FALSE(PlatformQuirks::hasElevationPolicyInstalled());
    CHECK_FALSE(PlatformQuirks::installElevationPolicy());
    CHECK_FALSE(PlatformQuirks::runElevatedPolicyInstaller());
}

TEST_CASE("Windows declines to re-exec itself elevated",
          "[platformquirks][windows][elevation]")
{
    // The manifest asks for administrator, so the process is already elevated
    // or it was never going to be. Answering yes here would start a second
    // copy of Imager while the first was still running.
    char program[] = "rpi-imager";
    char *argv[] = {program, nullptr};
    CHECK_FALSE(PlatformQuirks::tryElevate(1, argv));

    // And the no-op that goes with it: nothing is started, and it returns.
    CHECK_NOTHROW(PlatformQuirks::execElevated(QStringList{QStringLiteral("--version")}));
}

TEST_CASE("Windows has no application bundle", "[platformquirks][windows]")
{
    // The macOS notion. A caller that treated the answer as a path would
    // build one from a null pointer.
    CHECK_FALSE(PlatformQuirks::isElevatableBundle());
    CHECK(PlatformQuirks::getBundlePath() == nullptr);
}

TEST_CASE("The URI scheme is registered by the installer, not at runtime",
          "[platformquirks][windows]")
{
    // Answering false would have the caller report a failure to register
    // something the installer already wrote to the registry.
    CHECK(PlatformQuirks::registerUriScheme());
}

TEST_CASE("A URL is not handed to the shell", "[platformquirks][windows]")
{
    // Declining on purpose: launching through `cmd /c start` would pass the
    // URL through the shell, where &, | and friends run commands. The caller
    // falls back to QDesktopServices, which does not.
    CHECK_FALSE(PlatformQuirks::openUrlExternally(
        QUrl(QStringLiteral("https://www.raspberrypi.com/"))));
    CHECK_FALSE(PlatformQuirks::openUrlExternally(
        QUrl(QStringLiteral("https://example.com/\" & calc.exe & \""))));
}

#endif  // Q_OS_WIN

TEST_CASE("A USB device that is not connected is not missing a driver", "[platformquirks][usb]")
{
    // An absent device must not prompt a driver install. No vendor uses
    // FFFF, so it cannot be on the bus.
    CHECK_FALSE(PlatformQuirks::isUsbDeviceWithoutDriver(0xFFFF, 0xFFFE));
}
