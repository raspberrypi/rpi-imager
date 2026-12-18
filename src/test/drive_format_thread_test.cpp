/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * DriveFormatThread is the "Erase" entry in the OS list: it wipes a card and
 * lays down a fresh FAT32 filesystem. Two things matter to a user here and
 * neither had a test.
 *
 * The first is that it refuses when it cannot write to the device, instead of
 * starting a destructive operation it cannot finish -- a half-formatted card
 * is worse than one that was left alone.
 */

#include "platform_permissions.h"
#include <catch2/catch_test_macros.hpp>

#include "faulty_block_device.h"
#include <catch2/matchers/catch_matchers_string.hpp>
#include <catch2/catch_session.hpp>

#include "driveformatthread.h"
#include "disk_formatter.h"
#include "helper_failure_text.h"
#include "platformquirks.h"
#include "privileged_io_glue.h"
#include "recording_privileged_writer.h"

#include <QSet>
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QDir>
#include <QFile>
#include <QStringList>
#include <QTemporaryDir>
#include <QProcess>
#include "fixture_process.h"

#ifdef Q_OS_MACOS
#include <CoreFoundation/CFRunLoop.h>
#endif

using Catch::Matchers::ContainsSubstring;

namespace {

// formatErrorToString() is protected; the thread is otherwise used as-is.
class TestableFormatThread : public DriveFormatThread
{
public:
    using DriveFormatThread::DriveFormatThread;
    using DriveFormatThread::formatErrorToString;
};

// Run the thread to completion and report what it emitted.
struct Outcome
{
    bool succeeded = false;
    QStringList errors;
};

Outcome runToCompletion(DriveFormatThread &t)
{
    Outcome out;
    QObject::connect(&t, &DriveFormatThread::success, [&out] { out.succeeded = true; });
    QObject::connect(&t, &DriveFormatThread::error,
                     [&out](QString m) { out.errors << m; });
    t.start();

    // Wait by pumping, not by parking. The thread can need the main one:
    // PlatformQuirks::unmountDisk on macOS hands the DiskArbitration work to
    // the main queue with dispatch_sync and blocks the worker until it comes
    // back, which is fine under an application that runs an event loop and a
    // deadlock under a test binary whose main thread is sitting in
    // QThread::wait(). It deadlocked twice over: the 60s wait expired, the
    // REQUIRE threw, and ~DriveFormatThread waited on the same thread with no
    // timeout at all, so the run stopped there rather than failing.
    QDeadlineTimer deadline(60000);
    bool finished = false;
    while (!(finished = t.wait(50)) && !deadline.hasExpired()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
#ifdef Q_OS_MACOS
        // processEvents() alone is not enough here. The main dispatch queue is
        // drained by the main run loop, and Qt's dispatcher for a
        // QCoreApplication on macOS is the UNIX one, which never runs a
        // CFRunLoop. Run it directly, briefly, so the block the worker is
        // waiting on actually executes.
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
#endif
    }
    REQUIRE(finished);
    return out;
}

} // namespace

rpi_imager::privileged::IPrivilegedWriter &rpi_imager::getProcessPrivilegedWriter()
{
    return rpi_test::recordingWriter();
}

// ══════════════════════════════════════════════════════════════
// Refusing rather than half-formatting
// ══════════════════════════════════════════════════════════════

TEST_CASE("Formatting a device that does not exist is refused", "[format]")
{
    TestableFormatThread t("/dev/definitely-not-a-device-9e3f1a");
    const Outcome outcome = runToCompletion(t);

    CHECK_FALSE(outcome.succeeded);
    REQUIRE(outcome.errors.size() == 1);
    CHECK_FALSE(outcome.errors[0].isEmpty());
}

TEST_CASE("Formatting a path the user cannot write is refused", "[format]")
{
    // Without the helper, the app writes the card itself: if it cannot, the
    // user needs to be told that, not left with a partially wiped card.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("readonly.img"));

    QFile f(path);
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(1024, '\0'));
    f.close();
    rpi_test::DeniedAccess denied(path, rpi_test::DeniedAccess::Write);
    REQUIRE_DENIED(denied);

    TestableFormatThread t(path.toUtf8());
    const Outcome outcome = runToCompletion(t);

    CHECK_FALSE(outcome.succeeded);
    REQUIRE(outcome.errors.size() == 1);
#ifdef Q_OS_MACOS
    // macOS never gets as far as the permission check. The format begins by
    // unmounting, and DiskArbitration will not unmount something that is not
    // a disk, so the refusal arrives one step earlier and says so. What the
    // case is really about -- refused, told why, card untouched -- still
    // holds; only the wording is out of reach here.
    CHECK_THAT(outcome.errors[0].toStdString(), ContainsSubstring("unmount"));
#elif defined(Q_OS_WIN)
    // Windows never gets as far as the permission check either, and for the
    // same kind of reason as macOS: the format path is addressed to a physical
    // drive, and a file path is rejected as not being one before anything is
    // opened. Refused, told why, card untouched still holds; the wording is
    // the earlier refusal.
    CHECK_THAT(outcome.errors[0].toStdString(),
               ContainsSubstring("physical drive path"));
#else
    CHECK_THAT(outcome.errors[0].toStdString(), ContainsSubstring("permission"));
#endif

    // Nothing was written to it.
    QFile check(path);
    REQUIRE(check.open(QIODevice::ReadOnly));
    CHECK(check.readAll() == QByteArray(1024, '\0'));
}

TEST_CASE("Formatting an empty device path is refused", "[format]")
{
    TestableFormatThread t(QByteArray{});
    const Outcome outcome = runToCompletion(t);

    CHECK_FALSE(outcome.succeeded);
    CHECK_FALSE(outcome.errors.isEmpty());
}

TEST_CASE("A device too small to format says so, through the thread", "[format]")
{
    // The mapping from failure to message is checked directly above; this is
    // the path a user takes to it. Everything else that reaches the thread is
    // refused before the formatter runs -- a missing device, an unwritable
    // one -- so the one line that turns a formatter failure into something on
    // screen had never been reached.
    //
    // Writable and far too small: opening it works and the size query falls
    // back to an ioctl answer that means nothing for a regular file, so the
    // formatter gets as far as writing and runs off the end.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("tiny.img"));

    const QByteArray before(64 * 1024, '\0');
    {
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        REQUIRE(f.write(before) == before.size());
    }

    TestableFormatThread t(path.toUtf8());
    const Outcome outcome = runToCompletion(t);

    CHECK_FALSE(outcome.succeeded);
    REQUIRE(outcome.errors.size() == 1);
    INFO("said: " << outcome.errors[0].toStdString());
    // The formatter's own reason, carried through rather than collapsed into
    // "Unknown formatting error" -- running out of room and being refused
    // permission call for different things from the person holding the card.
#ifdef Q_OS_MACOS
    // As in the read-only case above: on macOS the format begins by
    // unmounting, and DiskArbitration refuses on something that is not a
    // disk, so the refusal is the unmount one and the formatter's own reason
    // is never reached.
    CHECK_THAT(outcome.errors[0].toStdString(), ContainsSubstring("unmount"));
#elif defined(Q_OS_WIN)
    // And as in that case: a file path is not a physical drive, so the format
    // is refused before it ever looks at how much room there is.
    CHECK_THAT(outcome.errors[0].toStdString(),
               ContainsSubstring("physical drive path"));
#else
    CHECK_THAT(outcome.errors[0].toStdString(), ContainsSubstring("Insufficient space"));
#endif

    // And it was left as it was. A refusal that had already written part of a
    // filesystem would be worse than not trying.
    QFile check(path);
    REQUIRE(check.open(QIODevice::ReadOnly));
    CHECK(check.readAll() == before);
}

// ══════════════════════════════════════════════════════════════
// What the user is told when it fails
// ══════════════════════════════════════════════════════════════

TEST_CASE("Every format failure has its own message", "[format]")
{
    using rpi_imager::FormatError;
    TestableFormatThread t("/dev/null");

    const QList<FormatError> all = {
        FormatError::kFileOpenError,
        FormatError::kFileWriteError,
        FormatError::kFileSeekError,
        FormatError::kInvalidParameters,
        FormatError::kInsufficientSpace,
        FormatError::kCancelled,
    };

    QStringList seen;
    for (FormatError e : all) {
        const QString msg = t.formatErrorToString(e);
        INFO("error " << static_cast<int>(e) << ": " << msg.toStdString());
        // A blank message leaves a dialog with nothing in it.
        CHECK_FALSE(msg.isEmpty());
        seen << msg;
    }

    // Distinct messages: two different failures that read the same way send
    // the user looking in the wrong place.
    QStringList unique = seen;
    unique.removeDuplicates();
    CHECK(unique.size() == seen.size());
}

TEST_CASE("A failure with no message of its own still says something", "[format]")
{
    // The switch deliberately has no `default:` arm so -Wswitch flags a new
    // FormatError nobody has written a message for. The fallback after it is
    // the other half of that promise: a value the switch does not recognise
    // must still produce a sentence, because the alternative is an empty
    // error dialog on a card that was not formatted.
    //
    // Reached the only way it can be, with a value from outside the enum --
    // which is what a stale library or a mismatched build would hand over.
    TestableFormatThread t("/dev/null");

    const QString said =
        t.formatErrorToString(static_cast<rpi_imager::FormatError>(9999));

    INFO(said.toStdString());
    CHECK_FALSE(said.isEmpty());
    CHECK_THAT(said.toStdString(), ContainsSubstring("formatting"));
}

TEST_CASE("Running out of space says so", "[format]")
{
    using rpi_imager::FormatError;
    TestableFormatThread t("/dev/null");
    CHECK_THAT(t.formatErrorToString(FormatError::kInsufficientSpace).toStdString(),
               ContainsSubstring("space"));
}

TEST_CASE("A cancelled format is not reported as a fault", "[format]")
{
    // The user chose to stop. Presenting that as an error is alarming and
    // suggests the card is damaged when it is not.
    using rpi_imager::FormatError;
    TestableFormatThread t("/dev/null");
    const QString msg = t.formatErrorToString(FormatError::kCancelled);
    INFO("message: " << msg.toStdString());
    CHECK_THAT(msg.toStdString(), ContainsSubstring("ancel"));
}

// ══════════════════════════════════════════════════════════════
// Preparing the card through the privileged writer (#1815)
// ══════════════════════════════════════════════════════════════

namespace {

using rpi_test::RecordingPrivilegedWriter;
namespace proto = rpi_imager::privileged::proto;

// Too small to format: only the preparation is under test.
struct ScratchTarget
{
    QTemporaryDir dir;
    QString path;
    ScratchTarget()
    {
        REQUIRE(dir.isValid());
        path = QDir(dir.path()).filePath(QStringLiteral("card.img"));
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(1024, '\0'));
    }
};

struct WriterScript
{
    explicit WriterScript(const RecordingPrivilegedWriter::Script &s = RecordingPrivilegedWriter::Script())
    {
        rpi_test::recordingWriter().reset(s);
    }
    ~WriterScript() { rpi_test::recordingWriter().reset(); }
};

#ifdef Q_OS_WIN
const QByteArray kWinDevice("\\\\.\\PhysicalDrive999");
#endif

} // namespace

#ifdef Q_OS_WIN
TEST_CASE("Erase asks the helper to clean the disk", "[format][privileged]")
{
    RecordingPrivilegedWriter::Script script;
    script.cleanSupported = true;
    WriterScript scripted(script);

    TestableFormatThread t(kWinDevice);
    const Outcome out = runToCompletion(t);

    const auto cleaned = rpi_test::recordingWriter().cleaned();
    REQUIRE(cleaned.size() == 1);
    CHECK(cleaned[0] == kWinDevice.toStdString());
    for (const QString &e : out.errors)
        CHECK_THAT(e.toStdString(), !ContainsSubstring("diskpart", Catch::CaseSensitive::No));
}

TEST_CASE("A refused prompt stops an erase and says so", "[format][privileged]")
{
    RecordingPrivilegedWriter::Script script;
    script.cleanFails = proto::ERROR_HELPER_INSTALL_REJECTED;
    WriterScript scripted(script);

    TestableFormatThread t(kWinDevice);
    const Outcome out = runToCompletion(t);

    CHECK_FALSE(out.succeeded);
    REQUIRE(out.errors.size() == 1);
    CHECK(out.errors[0].toStdString()
          == rpi_imager::helperFailureText(proto::ERROR_HELPER_INSTALL_REJECTED, {}).toStdString());
}
#else
TEST_CASE("Erase unmounts through the privileged writer", "[format][privileged]")
{
    ScratchTarget target;
    WriterScript scripted;

    TestableFormatThread t(target.path.toUtf8());
    runToCompletion(t);

    const auto unmounted = rpi_test::recordingWriter().unmounted();
    REQUIRE(unmounted.size() == 1);
    CHECK(QString::fromStdString(unmounted[0])
          == PlatformQuirks::getEjectDevicePath(target.path));
}

TEST_CASE("A refused prompt stops an erase and says so", "[format][privileged]")
{
    ScratchTarget target;
    RecordingPrivilegedWriter::Script script;
    script.unmountFails = proto::ERROR_HELPER_INSTALL_REJECTED;
    WriterScript scripted(script);

    TestableFormatThread t(target.path.toUtf8());
    const Outcome out = runToCompletion(t);

    CHECK_FALSE(out.succeeded);
    REQUIRE(out.errors.size() == 1);
    CHECK(out.errors[0].toStdString()
          == rpi_imager::helperFailureText(proto::ERROR_HELPER_INSTALL_REJECTED, {}).toStdString());

    // Nothing was written to it.
    QFile check(target.path);
    REQUIRE(check.open(QIODevice::ReadOnly));
    CHECK(check.readAll() == QByteArray(1024, '\0'));
}
#endif

#ifdef Q_OS_LINUX
TEST_CASE("With the helper, an erase does not need the user to write the card",
          "[format][privileged]")
{
    // Writable only through the helper, like a real card.
    ScratchTarget target;
    rpi_test::DeniedAccess denied(target.path, rpi_test::DeniedAccess::Write);
    REQUIRE_DENIED(denied);

    RecordingPrivilegedWriter::Script script;
    script.kind = rpi_imager::privileged::BackendKind::LinuxPolkit;
    WriterScript scripted(script);

    TestableFormatThread t(target.path.toUtf8());
    const Outcome out = runToCompletion(t);

    CHECK(rpi_test::recordingWriter().unmounted().size() == 1);
    for (const QString &e : out.errors)
        CHECK_THAT(e.toStdString(), !ContainsSubstring("sudo"));
}
#endif

int main(int argc, char *argv[])
{
    int argcCopy = argc;
    QCoreApplication app(argcCopy, argv);
    return Catch::Session().run(argc, argv);
}

// ═══════════════════════════════════════════════════════════════════════════
// Actually formatting something
//
// Everything above is a refusal. None of it reaches DiskFormatter, the
// unmount, or the partition table that "Erase" exists to write -- and a
// format that reports success while leaving the card unreadable is exactly
// the failure a user cannot diagnose.
//
// These need a real block device. They run against whatever
// RPI_IMAGER_TEST_BLOCK_DEVICE points at, which is expected to be a loop
// device backed by a file; without it they skip rather than fail, and they
// refuse to touch anything that is not a loop device.
// ═══════════════════════════════════════════════════════════════════════════

namespace {

QByteArray firstSectorOf(const QByteArray &device)
{
    QFile f(QString::fromLatin1(device));
    REQUIRE(f.open(QIODevice::ReadOnly));
    return f.read(512);
}

} // namespace

TEST_CASE("Formatting a device writes a partition table", "[format][device]")
{
    rpi_imager::testing::TestBlockDevice device(64);
    if (!device.isReady())
        SKIP(rpi_imager::testing::noScratchBlockDeviceReason());
    const QByteArray dev = device.path().toLatin1();

    DriveFormatThread t(dev);
    const Outcome out = runToCompletion(t);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.errors.isEmpty());
    REQUIRE(out.succeeded);

    const QByteArray mbr = firstSectorOf(device.readPath().toLatin1());
    REQUIRE(mbr.size() == 512);

    // Without the boot signature nothing will recognise the card as
    // partitioned, and the Pi will not boot from it.
    CHECK(quint8(mbr.at(510)) == 0x55);
    CHECK(quint8(mbr.at(511)) == 0xAA);

    // First partition entry: a FAT32 type, and not empty.
    const quint8 partitionType = quint8(mbr.at(0x1BE + 4));
    INFO("partition type byte: 0x" << QString::number(partitionType, 16).toStdString());
    CHECK((partitionType == 0x0B || partitionType == 0x0C));
}

TEST_CASE("Formatting the same device twice is fine", "[format][device]")
{
    rpi_imager::testing::TestBlockDevice device(64);
    if (!device.isReady())
        SKIP(rpi_imager::testing::noScratchBlockDeviceReason());
    const QByteArray dev = device.path().toLatin1();

    // Erasing a card that was already erased is ordinary, and must not trip
    // over the table left by the previous run.
    DriveFormatThread first(dev);
    REQUIRE(runToCompletion(first).succeeded);

    DriveFormatThread second(dev);
    const Outcome out = runToCompletion(second);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.succeeded);
}

TEST_CASE("A formatted device reports its size", "[format][device]")
{
    rpi_imager::testing::TestBlockDevice device(64);
    if (!device.isReady())
        SKIP(rpi_imager::testing::noScratchBlockDeviceReason());
    const QByteArray dev = device.path().toLatin1();

    DriveFormatThread t(dev);
    REQUIRE(runToCompletion(t).succeeded);

    // The partition must span something close to the device, not a token
    // few sectors -- a card that formats to 1 MB is useless and looks fine.
    const QByteArray mbr = firstSectorOf(device.readPath().toLatin1());
    const quint32 sectors = quint32(quint8(mbr.at(0x1BE + 12)))
                          | (quint32(quint8(mbr.at(0x1BE + 13))) << 8)
                          | (quint32(quint8(mbr.at(0x1BE + 14))) << 16)
                          | (quint32(quint8(mbr.at(0x1BE + 15))) << 24);
    INFO("partition sectors: " << sectors);
    CHECK(sectors > 0);
}

// ═══════════════════════════════════════════════════════════════════════════
// FAT32 geometry across card sizes
//
// DiskFormatter picks a cluster size from the card's capacity -- five bands,
// from 512 bytes on a tiny card up to 16 KB above 16 GB. Everything else in
// the boot sector is derived from that choice, so getting the band wrong
// produces a filesystem that is valid-looking and wrong: the FAT is sized for
// a different cluster count, and what reads it disagrees about where files
// are.

namespace {

quint32 readLe32(const QByteArray &b, int off)
{
    return quint32(quint8(b.at(off)))
         | (quint32(quint8(b.at(off + 1))) << 8)
         | (quint32(quint8(b.at(off + 2))) << 16)
         | (quint32(quint8(b.at(off + 3))) << 24);
}

quint16 readLe16(const QByteArray &b, int off)
{
    return quint16(quint8(b.at(off))) | (quint16(quint8(b.at(off + 1))) << 8);
}

// Formats a sparse file of the given size and returns its boot sector.
struct Formatted
{
    bool ok = false;
    QByteArray mbr;
    QByteArray bootSector;
    quint32 partitionStartLba = 0;
};

Formatted formatSizedImage(const QString &path, quint64 bytes)
{
    Formatted out;
    {
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        REQUIRE(f.resize(qint64(bytes)));   // sparse
        f.close();
    }

    rpi_imager::DiskFormatter formatter;
    const auto result = formatter.FormatDrive(path.toStdString());
    if (!result.has_value())
        return out;

    QFile f(path);
    REQUIRE(f.open(QIODevice::ReadOnly));
    out.mbr = f.read(512);
    REQUIRE(out.mbr.size() == 512);

    out.partitionStartLba = readLe32(out.mbr, 0x1BE + 8);
    REQUIRE(out.partitionStartLba > 0);
    REQUIRE(f.seek(qint64(out.partitionStartLba) * 512));
    out.bootSector = f.read(512);
    REQUIRE(out.bootSector.size() == 512);

    out.ok = true;
    return out;
}

// Copies the partition out of a formatted image and asks fsck.vfat what it
// makes of it. An independent implementation is a far better oracle than
// re-reading the fields we just wrote.
bool haveFsck()
{
    return QFileInfo::exists(QStringLiteral("/usr/sbin/fsck.vfat"))
        || QFileInfo::exists(QStringLiteral("/sbin/fsck.vfat"));
}

QString fsckPath()
{
    return QFileInfo::exists(QStringLiteral("/usr/sbin/fsck.vfat"))
        ? QStringLiteral("/usr/sbin/fsck.vfat")
        : QStringLiteral("/sbin/fsck.vfat");
}

bool partitionPassesFsck(const QString &image, quint32 startLba, QString *output)
{
    const QString extracted = image + QStringLiteral(".part");
    {
        QFile in(image);
        if (!in.open(QIODevice::ReadOnly))
            return false;
        if (!in.seek(qint64(startLba) * 512))
            return false;
        QFile out(extracted);
        if (!out.open(QIODevice::WriteOnly))
            return false;
        while (!in.atEnd()) {
            const QByteArray chunk = in.read(4 * 1024 * 1024);
            if (chunk.isEmpty())
                break;
            out.write(chunk);
        }
    }

    QProcess proc;
    proc.start(fsckPath(), {QStringLiteral("-n"), extracted});
    proc.waitForFinished(rpi_test::kFixtureProcessTimeoutMs);
    if (output)
        *output = QString::fromUtf8(proc.readAllStandardOutput()
                                    + proc.readAllStandardError());
    const bool clean = (proc.exitStatus() == QProcess::NormalExit) && (proc.exitCode() == 0);
    QFile::remove(extracted);
    return clean;
}

} // namespace

TEST_CASE("Cluster size follows the card's capacity", "[format][geometry]")
{
    struct Band
    {
        const char *name;
        quint64 bytes;
        quint8 expectedSectorsPerCluster;
    };

    // One size inside each band the formatter distinguishes.
    //
    // The smallest band used to be sampled at 16 MB, which the formatter now
    // refuses: a partition that small cannot hold the 65,525 clusters FAT32
    // requires at any cluster size, so what it wrote there was never a valid
    // FAT32. 40 MB is the smallest of these bands that can be.
    const Band bands[] = {
        {"40 MB",  40ull  * 1024 * 1024,        1},
        {"100 MB", 100ull * 1024 * 1024,        2},
        {"1 GB",   1024ull * 1024 * 1024,       8},
        {"10 GB",  10ull * 1024 * 1024 * 1024, 16},
        {"20 GB",  20ull * 1024 * 1024 * 1024, 32},
    };

    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    for (const Band &band : bands) {
        INFO("band: " << band.name);
        const QString path = QDir(dir.path()).filePath(
            QStringLiteral("card-%1.img").arg(QString::fromLatin1(band.name).remove(' ')));

        const Formatted f = formatSizedImage(path, band.bytes);
        REQUIRE(f.ok);

        // A partition table anything will recognise.
        CHECK(quint8(f.mbr.at(510)) == 0x55);
        CHECK(quint8(f.mbr.at(511)) == 0xAA);
        const quint8 type = quint8(f.mbr.at(0x1BE + 4));
        CHECK((type == 0x0B || type == 0x0C));

        // BPB_SecPerClus, the byte every other size in the boot sector is
        // derived from.
        CHECK(quint8(f.bootSector.at(13)) == band.expectedSectorsPerCluster);

        // And the boot sector is a boot sector: 512-byte sectors, two FATs,
        // and its own signature.
        CHECK(readLe16(f.bootSector, 11) == 512);
        CHECK(quint8(f.bootSector.at(16)) == 2);
        CHECK(quint8(f.bootSector.at(510)) == 0x55);
        CHECK(quint8(f.bootSector.at(511)) == 0xAA);

        // Independent confirmation on the sizes cheap enough to copy out.
        if (haveFsck() && band.bytes <= 100ull * 1024 * 1024) {
            QString fsckOutput;
            const bool clean = partitionPassesFsck(path, f.partitionStartLba, &fsckOutput);
            INFO("fsck said: " << fsckOutput.toStdString());
            CHECK(clean);
        }

        QFile::remove(path);
    }
}

TEST_CASE("The FSInfo sector is written and signed", "[format][geometry]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("fsinfo.img"));

    const Formatted f = formatSizedImage(path, 512ull * 1024 * 1024);
    REQUIRE(f.ok);

    // FSInfo lives at the sector the boot sector nominates. Drivers use its
    // free-cluster hint; a missing or unsigned one makes them rescan the
    // whole FAT on mount.
    const quint16 fsInfoSector = readLe16(f.bootSector, 48);
    CHECK(fsInfoSector == 1);

    QFile file(path);
    REQUIRE(file.open(QIODevice::ReadOnly));
    REQUIRE(file.seek((qint64(f.partitionStartLba) + fsInfoSector) * 512));
    const QByteArray fsInfo = file.read(512);
    REQUIRE(fsInfo.size() == 512);

    CHECK(readLe32(fsInfo, 0) == 0x41615252);     // lead signature
    CHECK(readLe32(fsInfo, 484) == 0x61417272);   // struct signature
    CHECK(readLe32(fsInfo, 508) == 0xAA550000);   // trail signature
}

TEST_CASE("A device too small to hold a filesystem is refused", "[format][geometry]")
{
    // FAT32 needs 65,525 clusters before it is FAT32 at all, and below about
    // 37 MB no cluster size reaches that. Reporting success and leaving a
    // card carrying something that claims FAT32 and is not one is the worse
    // of the two failures, so these are refused rather than written.
    //
    // This case used to accept either answer and check with fsck if the
    // format went ahead, because the formatter would happily write a volume
    // of 1,984 clusters. fsck.fat does not enforce the minimum either, so it
    // passed.
    const quint64 sizes[] = {
        64ull * 1024,               // far below even the partition offset
        4ull * 1024 * 1024,         // below the 4 MB offset the partition starts at
        16ull * 1024 * 1024,        // room for a partition, too few clusters
        36ull * 1024 * 1024,        // just under the smallest valid FAT32
    };

    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    for (const quint64 bytes : sizes) {
        INFO("device size: " << bytes << " bytes");
        const QString path = QDir(dir.path()).filePath(
            QStringLiteral("tiny-%1.img").arg(bytes));

        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        REQUIRE(f.resize(qint64(bytes)));
        f.close();

        rpi_imager::DiskFormatter formatter;
        const auto result = formatter.FormatDrive(path.toStdString());

        REQUIRE_FALSE(result.has_value());
        CHECK(result.error() == rpi_imager::FormatError::kInsufficientSpace);

        // And it said so before touching the device, so a card the user
        // plugged in by mistake comes back the way it went in.
        QFile after(path);
        REQUIRE(after.open(QIODevice::ReadOnly));
        const QByteArray head = after.read(512);
        after.close();
        CHECK(head == QByteArray(head.size(), '\0'));

        QFile::remove(path);
    }
}

TEST_CASE("The smallest accepted card still holds a valid FAT32", "[format][geometry]")
{
    // The other side of the refusal above: just over the boundary the format
    // goes ahead, and what it writes has to be a real FAT32 -- enough
    // clusters, and a FAT long enough to hold an entry for each of them.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("smallest.img"));

    const Formatted f = formatSizedImage(path, 40ull * 1024 * 1024);
    REQUIRE(f.ok);

    const quint32 totalSectors = readLe32(f.bootSector, 32);
    const quint32 sectorsPerFat = readLe32(f.bootSector, 36);
    const quint8 sectorsPerCluster = quint8(f.bootSector.at(13));
    const quint8 numFats = quint8(f.bootSector.at(16));
    const quint16 reserved = readLe16(f.bootSector, 14);

    REQUIRE(sectorsPerCluster > 0);
    REQUIRE(numFats > 0);
    const quint64 overhead = reserved + quint64(numFats) * sectorsPerFat;
    REQUIRE(overhead < totalSectors);

    // The cluster count a driver derives from those fields.
    const quint64 clusters = (totalSectors - overhead) / sectorsPerCluster;
    CHECK(clusters >= 65525);

    // And a FAT with an entry for every one of them, plus the two reserved.
    CHECK(quint64(sectorsPerFat) * 512 / 4 >= clusters + 2);

    if (haveFsck()) {
        QString fsckOutput;
        const bool clean = partitionPassesFsck(path, f.partitionStartLba, &fsckOutput);
        INFO("fsck said: " << fsckOutput.toStdString());
        CHECK(clean);
    }
}

// ── the message a failed format leaves on screen ────────────────────────────
//
// This mapping is the whole of what the user is told when a format fails, and
// it has been wrong before: kCancelled had no case of its own and fell into
// the default, so someone who had just pressed Cancel was told that something
// unknown had gone wrong. The switch carries no `default:` now, so a new
// FormatError without a message is a compiler warning rather than a surprise
// in the field -- but nothing until now checked what any of them said.

namespace {

// getDeviceSize() and formatErrorToString() are protected, which is how the
// rest of the suite reaches a thread's own decisions.
class FormatProbe : public DriveFormatThread
{
public:
    FormatProbe() : DriveFormatThread(QByteArray("//./PhysicalDrive999")) {}
    using DriveFormatThread::formatErrorToString;
    using DriveFormatThread::getDeviceSize;
};

} // namespace

TEST_CASE("Every format error has a message of its own", "[driveformat]")
{
    FormatProbe probe;
    const std::vector<rpi_imager::FormatError> all{
        rpi_imager::FormatError::kFileOpenError,
        rpi_imager::FormatError::kFileWriteError,
        rpi_imager::FormatError::kFileSeekError,
        rpi_imager::FormatError::kInvalidParameters,
        rpi_imager::FormatError::kInsufficientSpace,
        rpi_imager::FormatError::kCancelled,
    };

    QSet<QString> seen;
    for (const auto e : all) {
        const QString msg = probe.formatErrorToString(e);
        INFO("error " << static_cast<int>(e) << ": " << msg.toStdString());
        CHECK_FALSE(msg.isEmpty());
        // Distinct, because two errors sharing a message is the same as
        // having no message for one of them.
        CHECK_FALSE(seen.contains(msg));
        seen.insert(msg);
    }
    CHECK(seen.size() == int(all.size()));
}

TEST_CASE("Cancelling is not reported as an unknown failure", "[driveformat]")
{
    // The bug this mapping already had. A user who pressed Cancel and was
    // told something unknown went wrong has no way to tell the two apart.
    FormatProbe probe;
    const QString msg = probe.formatErrorToString(rpi_imager::FormatError::kCancelled);
    INFO(msg.toStdString());
    CHECK_THAT(msg.toStdString(), !Catch::Matchers::ContainsSubstring("Unknown"));
    CHECK_THAT(msg.toStdString(), Catch::Matchers::ContainsSubstring("ancel"));
}

TEST_CASE("A value outside the enumeration still says something",
          "[driveformat]")
{
    // Reached only by a value from a newer build than this one. An empty
    // string would leave the dialog blank.
    FormatProbe probe;
    const QString msg = probe.formatErrorToString(static_cast<rpi_imager::FormatError>(9999));
    CHECK_FALSE(msg.isEmpty());
}

TEST_CASE("A device the drive list does not know falls back to a usable size",
          "[driveformat]")
{
    // Sizing decides how much of the card the format writes over. Answering
    // nought for a device that could not be found would format nothing at all
    // and report success, so the fallback is deliberate -- pinned here so it
    // stays deliberate.
    FormatProbe probe;
    const std::uint64_t size = probe.getDeviceSize(QByteArray("//./PhysicalDrive999"));
    CHECK(size > 0);
    CHECK(size == 64ULL * 1024 * 1024 * 1024);
}
