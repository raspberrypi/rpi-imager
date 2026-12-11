// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// What the Linux helper refuses: clients without the session token, socket
// paths it did not make, system disks, and logs it would follow a link into.

#include <catch2/catch_test_macros.hpp>

#include "linux/helper_log.h"
#include "linux/service_impl.h"
#include "../linux/helper_maintenance.h"
#include "../linux/elevation_path.h"
#include "wire/handshake.h"

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

using namespace rpi_imager::writer;
namespace linux_maint = rpi_imager::linux_maint;
namespace wire = rpi_imager::privileged::wire;

namespace {

const std::string kToken(wire::kSessionTokenHex, 'a');

std::string tempDir() {
    char tmpl[] = "/tmp/rpi-imager-sec-test.XXXXXX";
    REQUIRE(::mkdtemp(tmpl));
    return tmpl;
}

std::string readAll(const std::string& path) {
    std::string out;
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        char buf[256];
        for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) out.append(buf, n);
        std::fclose(f);
    }
    return out;
}

} // namespace

TEST_CASE("Only the client's socket path is accepted", "[privileged][linux][security]")
{
    const std::string prefix = wire::kLinuxSocketPrefix;
    CHECK(isClientSocketPath(prefix + std::string(32, 'f')));
    CHECK(isClientSocketPath(prefix + "0123456789abcdef0123456789abcdef"));
    CHECK_FALSE(isClientSocketPath(prefix + std::string(31, 'f')));
    CHECK_FALSE(isClientSocketPath(prefix + std::string(33, 'f')));
    CHECK_FALSE(isClientSocketPath(prefix + std::string(32, 'F')));
    CHECK_FALSE(isClientSocketPath(prefix + "../../etc/passwd0123456789abcdef"));
    CHECK_FALSE(isClientSocketPath("/etc/shadow"));
    CHECK_FALSE(isClientSocketPath("/home/pi/rpi-imager-writer-" + std::string(32, 'f')));
    CHECK_FALSE(isClientSocketPath(""));
}

TEST_CASE("The session token comes from stdin whole or not at all", "[privileged][linux][security]")
{
    int p[2];
    REQUIRE(::pipe(p) == 0);

    SECTION("a token and newline") {
        REQUIRE(::write(p[1], (kToken + "\n").data(), kToken.size() + 1) > 0);
        CHECK(readSessionToken(p[0], 1000) == kToken);
    }
    SECTION("not hex") {
        const std::string bad(wire::kSessionTokenHex, 'z');
        REQUIRE(::write(p[1], bad.data(), bad.size()) > 0);
        CHECK(readSessionToken(p[0], 1000).empty());
    }
    SECTION("cut short") {
        REQUIRE(::write(p[1], kToken.data(), 10) > 0);
        ::close(p[1]);
        p[1] = -1;
        CHECK(readSessionToken(p[0], 1000).empty());
    }
    SECTION("nothing, as when started by hand") {
        CHECK(readSessionToken(p[0], 100).empty());
    }
    ::close(p[0]);
    if (p[1] >= 0) ::close(p[1]);
}

TEST_CASE("A client is served only after sending the token", "[privileged][linux][security]")
{
    int fds[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

    SECTION("the right token") {
        REQUIRE(::write(fds[0], kToken.data(), kToken.size()) > 0);
        CHECK(clientPresentsToken(fds[1], kToken, 1000));
    }
    SECTION("a wrong one") {
        const std::string wrong(wire::kSessionTokenHex, 'b');
        REQUIRE(::write(fds[0], wrong.data(), wrong.size()) > 0);
        CHECK_FALSE(clientPresentsToken(fds[1], kToken, 1000));
    }
    SECTION("a request instead, as the reported proof of concept sends") {
        const std::string frame("\x10\x00\x00\x00\x08\x0a\x10\x01\x1a\x0a/dev/loop0", 20);
        REQUIRE(::write(fds[0], frame.data(), frame.size()) > 0);
        CHECK_FALSE(clientPresentsToken(fds[1], kToken, 200));
    }
    SECTION("nothing") {
        CHECK_FALSE(clientPresentsToken(fds[1], kToken, 100));
    }
    ::close(fds[0]);
    ::close(fds[1]);
}

TEST_CASE("Logged values cannot start a line", "[privileged][linux][security]")
{
    const std::string injected = escapeForLog("unmount ok path=/tmp/x\n/tmp/evil.so\r\\");
    CHECK(injected.find('\n') == std::string::npos);
    CHECK(injected.find('\r') == std::string::npos);
    CHECK(injected == "unmount ok path=/tmp/x\\x0a/tmp/evil.so\\x0d\\x5c");
    CHECK(escapeForLog("listDrives count=3") == "listDrives count=3");
}

TEST_CASE("The log is never opened through a link", "[privileged][linux][security]")
{
    const std::string dir = tempDir();
    const std::string log = dir + "/" + kHelperLogName;
    const std::string target = dir + "/target";
    {
        std::FILE* f = std::fopen(target.c_str(), "w");
        REQUIRE(f);
        std::fputs("untouched\n", f);
        std::fclose(f);
    }

    SECTION("a plain file is appended to") {
        const int fd = openHelperLog(dir.c_str());
        REQUIRE(fd >= 0);
        ::close(fd);
        struct stat st {};
        REQUIRE(::lstat(log.c_str(), &st) == 0);
        CHECK(S_ISREG(st.st_mode));
    }
    SECTION("a symlink in its place is refused") {
        REQUIRE(::symlink(target.c_str(), log.c_str()) == 0);
        CHECK(openHelperLog(dir.c_str()) < 0);
        CHECK(readAll(target) == "untouched\n");
    }
    SECTION("a hard link in its place is refused") {
        REQUIRE(::link(target.c_str(), log.c_str()) == 0);
        CHECK(openHelperLog(dir.c_str()) < 0);
        CHECK(readAll(target) == "untouched\n");
    }
    SECTION("a directory others can write to is refused") {
        REQUIRE(::chmod(dir.c_str(), 0777) == 0);
        CHECK(openHelperLog(dir.c_str()) < 0);
        ::chmod(dir.c_str(), 0700);
    }
    SECTION("a directory that is a link is refused") {
        const std::string link = dir + "/elsewhere";
        REQUIRE(::symlink(dir.c_str(), link.c_str()) == 0);
        CHECK(openHelperLog(link.c_str()) < 0);
        ::unlink(link.c_str());
    }
    ::unlink(log.c_str());
    ::unlink(target.c_str());
    ::rmdir(dir.c_str());
}

TEST_CASE("System mounts are found in mountinfo", "[privileged][linux][security]")
{
    const std::vector<dev_t> sda{makedev(8, 0), makedev(8, 1), makedev(8, 2)};
    auto none = [](const std::string&) -> dev_t { return 0; };

    CHECK(linux_maint::systemMountOn(
              "22 1 8:2 / / rw,relatime shared:1 - ext4 /dev/sda2 rw\n", sda, none) == "/");
    CHECK(linux_maint::systemMountOn(
              "22 1 8:2 / / rw shared:1 master:2 - ext4 /dev/sda2 rw\n", sda, none) == "/");
    CHECK(linux_maint::systemMountOn(
              "31 22 8:1 / /boot/firmware rw - vfat /dev/sda1 rw\n", sda, none)
          == "/boot/firmware");
    CHECK(linux_maint::systemMountOn("30 22 8:2 / /home rw - ext4 /dev/sda2 rw\n", sda, none)
          == "/home");
    CHECK(linux_maint::systemMountOn("30 22 8:2 / /homework rw - ext4 /dev/sda2 rw\n", sda, none)
          .empty());
    CHECK(linux_maint::systemMountOn(
              "40 22 8:1 / /media/pi/My\\040Card rw - vfat /dev/sda1 rw\n", sda, none).empty());
    CHECK(linux_maint::systemMountOn(
              "22 1 8:18 / / rw - ext4 /dev/sdb2 rw\n", sda, none).empty());

    // btrfs reports an anonymous device; only the source names the disk.
    const std::vector<dev_t> nvme{makedev(259, 0), makedev(259, 2)};
    auto nvmeSource = [](const std::string& s) -> dev_t {
        return s == "/dev/nvme0n1p2" ? makedev(259, 2) : 0;
    };
    CHECK(linux_maint::systemMountOn(
              "22 1 0:31 /@ / rw - btrfs /dev/nvme0n1p2 rw\n", nvme, nvmeSource) == "/");
}

TEST_CASE("The disk holding / is a system disk", "[privileged][linux][security]")
{
    CHECK(linux_maint::systemDiskReason("/etc/passwd") == "not a block device");

    struct stat root {};
    REQUIRE(::stat("/", &root) == 0);
    char node[64];
    std::snprintf(node, sizeof(node), "/dev/block/%u:%u", major(root.st_dev), minor(root.st_dev));
    struct stat st {};
    if (major(root.st_dev) == 0 || ::stat(node, &st) != 0 || !S_ISBLK(st.st_mode)) {
        SKIP("/ is not on a block device here");
    }
    const std::string why = linux_maint::systemDiskReason(node);
    INFO(node << ": " << why);
    CHECK_FALSE(why.empty());
}

TEST_CASE("A file others could replace is not run as root", "[privileged][linux][security]")
{
    using rpi_imager::linux_elevation::elevationPathFault;
    const uid_t me = ::geteuid();
    const std::string dir = tempDir();   // 0700, in sticky /tmp
    const std::string sub = dir + "/apps";
    const std::string file = sub + "/Imager.AppImage";
    REQUIRE(::mkdir(sub.c_str(), 0755) == 0);
    {
        std::FILE* f = std::fopen(file.c_str(), "w");
        REQUIRE(f);
        std::fclose(f);
    }
    REQUIRE(::chmod(file.c_str(), 0755) == 0);

    SECTION("a private file in private folders is fine, sticky /tmp above it included") {
        CHECK(elevationPathFault(file, me) == "");
    }
    SECTION("a file anyone can write") {
        REQUIRE(::chmod(file.c_str(), 0757) == 0);
        CHECK(elevationPathFault(file, me) == file + " is writable by everyone");
    }
    SECTION("a folder anyone can write, where the file can be swapped") {
        REQUIRE(::chmod(sub.c_str(), 0777) == 0);
        CHECK(elevationPathFault(file, me) == sub + " is writable by everyone");
    }
    SECTION("that folder made sticky protects the file again") {
        REQUIRE(::chmod(sub.c_str(), 01777) == 0);
        CHECK(elevationPathFault(file, me) == "");
    }
    SECTION("a folder higher up counts too") {
        REQUIRE(::chmod(dir.c_str(), 0777) == 0);
        CHECK(elevationPathFault(file, me) == dir + " is writable by everyone");
    }
    SECTION("a link is judged by where it leads") {
        const std::string link = dir + "/link";
        REQUIRE(::chmod(sub.c_str(), 0777) == 0);
        REQUIRE(::symlink(file.c_str(), link.c_str()) == 0);
        CHECK(elevationPathFault(link, me) == sub + " is writable by everyone");
        ::unlink(link.c_str());
    }
    SECTION("someone else's file") {
        CHECK(elevationPathFault(file, me + 1) == file + " belongs to another user");
    }
    SECTION("root's files are fine for anyone") {
        CHECK(elevationPathFault("/usr/bin/env", me + 1) == "");
    }
    SECTION("a missing file") {
        CHECK(elevationPathFault(dir + "/absent", me) == "cannot resolve " + dir + "/absent");
    }
    SECTION("the test binary itself, as the helper checks its own") {
        CHECK(elevationPathFault("/proc/self/exe", me) == "");
    }
    ::chmod(dir.c_str(), 0700);
    ::chmod(sub.c_str(), 0700);
    ::unlink(file.c_str());
    ::rmdir(sub.c_str());
    ::rmdir(dir.c_str());
}
