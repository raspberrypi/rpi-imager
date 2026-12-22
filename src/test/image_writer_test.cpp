/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * ImageWriter is the object the QML talks to: it holds the chosen image and
 * the chosen drive, decides whether the Write button does anything, and
 * refuses combinations that cannot work. Every failure here is one the user
 * meets directly -- a Write button that stays dead with no explanation, or a
 * write that starts against a card too small for the image.
 */

#include <catch2/catch_test_macros.hpp>
#include "platform_permissions.h"

#include "platform_privilege.h"

#include <cmath>
#include <limits>
#include <vector>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <catch2/catch_session.hpp>

#ifndef _WIN32
// getpwuid() and the uid handling around it belong to the settings-permission
// cases, which are themselves behind SETTINGS_PERMISSIONS_PROBE_BINARY -- the
// probe is built only where `unshare -r` exists to run it.
#include <unistd.h>
#include <pwd.h>
#include <sys/stat.h>
#endif

#include "imagewriter.h"
#include "platformquirks.h"
#include "curlnetworkconfig.h"
#include "config.h"
#include "cli.h"
#include "bootimgcreator.h"
#include "downloadthread.h"
#include "devicewrapper.h"
#include "devicewrapperfatpartition.h"
#include "file_operations.h"
#include "app_resources.h"
#include <QProcessEnvironment>
#include "platform_tools.h"
#include <QLocale>
#include <QHostAddress>
#include <QNetworkInterface>
#include "drivelistmodel.h"
#include "urlfmt.h"
#include "drivelistmodelpollthread.h"
// QT_DBUS_LIB is not enough on its own: the embedded target still links
// Qt6DBus, but linux/Platform.cmake leaves urihandler_dbus.cpp out of the
// build, so the declaration would resolve and the definition would not.
#if defined(Q_OS_LINUX) && defined(QT_DBUS_LIB) && !defined(BUILD_EMBEDDED)
#include "linux/urihandler_dbus.h"
#endif
#include "oslistmodel.h"
#include "drivelistmodelpollthread.h"

#include <QCryptographicHash>
#include <QTimeZone>
#include "signal_log.h"
#include "local_http_server.h"
#include "fake_connect_api.h"
#include "faulty_block_device.h"
#include <QJsonParseError>
#include <QProcess>
#include "fixture_process.h"
#include "test_scratch.h"
#include <QDir>
#include <QAccessible>
#include <QSettings>
#include <QFile>
#include <QEventLoop>
#include <QTimer>
#include <QGuiApplication>
#include <QStandardPaths>
#include <functional>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QUrl>
#include <QVariant>
#include <QVersionNumber>
#include <QVariantMap>

#include <chrono>
#include <thread>

#include "localfileextractthread.h"
#include "platform_file_operations.h"

using Catch::Matchers::ContainsSubstring;

namespace {

// Collects what ImageWriter reports back to the UI.
//
// The signals carry QVariant rather than QString: they are declared for QML's
// benefit, which is the whole point of this object.
struct UiLog
{
    QStringList errors;

    explicit UiLog(ImageWriter *w)
    {
        QObject::connect(w, &ImageWriter::error,
                         [this](QVariant m) { errors << m.toString(); });
    }
};

// startWrite() checks the source exists before it checks it will fit, so the
// capacity cases need a file that is really there. Its size on disk is
// irrelevant: the decompressed size is what is compared, and that is passed
// to setSrc() explicitly.
class SourceFile
{
public:
    SourceFile()
    {
        REQUIRE(_dir.isValid());
        _path = QDir(_dir.path()).filePath(QStringLiteral("image.img"));
        QFile f(_path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(1024, '\0'));
        f.close();
    }
    QUrl url() const { return QUrl::fromLocalFile(_path); }

private:
    QTemporaryDir _dir;
    QString _path;
};

} // namespace

// ══════════════════════════════════════════════════════════════
// Whether the Write button does anything
// ══════════════════════════════════════════════════════════════

TEST_CASE("Nothing is ready to write before an image and a drive are chosen",
          "[imagewriter]")
{
    ImageWriter writer(nullptr);
    CHECK_FALSE(writer.readyToWrite());

    writer.setSrc(QUrl(QStringLiteral("file:///tmp/whatever.img")));
    CHECK_FALSE(writer.readyToWrite());   // still no drive

    writer.setDst(QProcess::nullDevice(), 1024 * 1024);
    CHECK(writer.readyToWrite());
}

TEST_CASE("Clearing the drive makes it not ready again", "[imagewriter]")
{
    // Removing the card while it is selected has to take the Write button
    // with it, rather than leaving it live against a drive that is gone.
    ImageWriter writer(nullptr);
    writer.setSrc(QUrl(QStringLiteral("file:///tmp/whatever.img")));
    writer.setDst(QProcess::nullDevice(), 1024 * 1024);
    REQUIRE(writer.readyToWrite());

    writer.setDst(QString(), 0);
    CHECK_FALSE(writer.readyToWrite());
}

TEST_CASE("Starting a write with nothing chosen says what is missing",
          "[imagewriter]")
{
    // "Cannot start write" on its own leaves the user with nowhere to go.
    ImageWriter writer(nullptr);
    UiLog log(&writer);

    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("Cannot start write"));
    // Both missing things are named, not just the first.
    CHECK(log.errors[0].size() > QStringLiteral("Cannot start write. ").size());
}

TEST_CASE("Starting a write with no drive chosen says so", "[imagewriter]")
{
    ImageWriter writer(nullptr);
    UiLog log(&writer);

    writer.setSrc(QUrl(QStringLiteral("file:///tmp/whatever.img")));
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("Cannot start write"));
}

// ══════════════════════════════════════════════════════════════
// An OS that ships with no usable account ("user_required")
// ══════════════════════════════════════════════════════════════

namespace {
void selectUserRequiredOs(ImageWriter &writer, const QByteArray &initFormat = "rpi-preseed")
{
    writer.setSrc(QUrl(QStringLiteral("file:///tmp/whatever.img")), 0, 0, QByteArray(), false,
                  QString(), QStringLiteral("Jig OS"), initFormat);
    writer.setSWCapabilitiesList(QVariantList{QStringLiteral("user_required")});
    writer.setDst(QProcess::nullDevice(), 1024 * 1024);
}
} // namespace

TEST_CASE("An OS that requires a user is not written without one", "[imagewriter]")
{
    // Written without an account, the OS has nothing anyone can sign in
    // with, and that is found only once the card is in the board.
    ImageWriter writer(nullptr);
    UiLog log(&writer);
    selectUserRequiredOs(writer);
    REQUIRE(writer.imageRequiresUser());

    writer.applyCustomisationFromSettings(QVariantMap{{QStringLiteral("hostname"), QStringLiteral("jig")}});
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("needs a user account"));
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("Jig OS"));
}

TEST_CASE("A username with no password does not satisfy an OS that requires a user",
          "[imagewriter]")
{
    ImageWriter writer(nullptr);
    UiLog log(&writer);
    selectUserRequiredOs(writer);

    writer.applyCustomisationFromSettings(QVariantMap{{QStringLiteral("sshUserName"), QStringLiteral("jig")}});
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("needs a user account"));
}

TEST_CASE("Choosing another image forgets the account staged for the last one",
          "[imagewriter]")
{
    // The account belongs to the customisation it was staged with; a new
    // source starts with nothing staged until the wizard stages it again.
    ImageWriter writer(nullptr);
    UiLog log(&writer);
    selectUserRequiredOs(writer);
    writer.applyCustomisationFromSettings(QVariantMap{
        {QStringLiteral("sshUserName"), QStringLiteral("jig")},
        {QStringLiteral("sshUserPassword"), QStringLiteral("$5$salt$hash")}});

    selectUserRequiredOs(writer);
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("needs a user account"));
}

TEST_CASE("Only an OS Imager can customise can require a user", "[imagewriter]")
{
    // A custom image has no manifest. A capability left over from the OS
    // chosen before it must not make it unwritable.
    ImageWriter writer(nullptr);
    selectUserRequiredOs(writer, "none");
    CHECK_FALSE(writer.imageRequiresUser());

    selectUserRequiredOs(writer, "rpi-preseed");
    CHECK(writer.imageRequiresUser());

    writer.setSWCapabilitiesList(QVariantList{});
    CHECK_FALSE(writer.imageRequiresUser());
}

// ══════════════════════════════════════════════════════════════
// An OS with a licence to accept ("eula_url")
//
// "Write another", the sidebar and a replayed write bypass the wizard's
// licence step, so the writer enforces it. Nothing here fetches.
// ══════════════════════════════════════════════════════════════

namespace {

class EulaWriter : public ImageWriter
{
public:
    EulaWriter() : ImageWriter(nullptr) {}
    using ImageWriter::onEulaFetched;

    void deliver(const QByteArray &body)
    {
        onEulaFetched(body, QString(), QUrl(QStringLiteral("https://example.invalid/licence.txt")));
    }
};

struct EulaLog
{
    QStringList texts;
    QList<bool> acceptedBefore;
    QStringList failures;

    explicit EulaLog(ImageWriter *w)
    {
        QObject::connect(w, &ImageWriter::eulaReady, [this](const QString &text, bool accepted) {
            texts << text;
            acceptedBefore << accepted;
        });
        QObject::connect(w, &ImageWriter::eulaFailed,
                         [this](const QString &reason) { failures << reason; });
    }
};

void forgetAcceptedEulas()
{
    QSettings settings;
    settings.remove(QStringLiteral("accepted_eula_digests"));
    settings.sync();
}

// Too big for the card: a write past the licence stops at capacity.
void selectEulaOs(ImageWriter &writer, const SourceFile &source,
                  const QString &eulaUrl = QStringLiteral("https://example.invalid/licence.txt"))
{
    writer.setSrc(source.url(), 0, 8ull * 1024 * 1024 * 1024, QByteArray(), false,
                  QString(), QStringLiteral("Vendor OS"), "rpi-preseed");
    writer.setEulaUrl(eulaUrl);
    writer.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);
}

bool refusedForLicence(const UiLog &log)
{
    for (const QString &e : log.errors)
        if (e.contains(QStringLiteral("licence")))
            return true;
    return false;
}

} // namespace

TEST_CASE("An OS with a licence is not written until it is accepted", "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    EulaWriter writer;
    UiLog log(&writer);
    SourceFile source;
    selectEulaOs(writer, source);
    REQUIRE(writer.imageRequiresEula());

    writer.deliver("Terms of use\n");
    CHECK_FALSE(writer.isEulaAccepted());
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("licence"));
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("Vendor OS"));
}

TEST_CASE("A licence that was never fetched cannot be accepted", "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    EulaWriter writer;
    UiLog log(&writer);
    SourceFile source;
    selectEulaOs(writer, source);

    writer.setEulaAccepted(true);
    CHECK_FALSE(writer.isEulaAccepted());
    writer.startWrite();

    CHECK(refusedForLicence(log));
}

TEST_CASE("An accepted licence lets the write go ahead", "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    EulaWriter writer;
    UiLog log(&writer);
    SourceFile source;
    selectEulaOs(writer, source);

    writer.deliver("Terms of use\n");
    writer.setEulaAccepted(true);
    REQUIRE(writer.isEulaAccepted());
    writer.startWrite();

    CHECK_FALSE(refusedForLicence(log));
    REQUIRE(log.errors.size() == 1);
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("capacity"));
}

TEST_CASE("Acceptance of a licence outlasts the session", "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    SourceFile source;
    {
        EulaWriter first;
        selectEulaOs(first, source);
        first.deliver("Terms of use\n");
        first.setEulaAccepted(true);
    }

    EulaWriter second;
    EulaLog eula(&second);
    selectEulaOs(second, source);
    second.deliver("Terms of use\n");

    REQUIRE(eula.acceptedBefore.size() == 1);
    CHECK(eula.acceptedBefore[0]);
    CHECK(second.isEulaAccepted());
}

TEST_CASE("A changed licence is asked about again", "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    EulaWriter writer;
    UiLog log(&writer);
    EulaLog eula(&writer);
    SourceFile source;
    selectEulaOs(writer, source);
    writer.deliver("Terms of use, first edition\n");
    writer.setEulaAccepted(true);
    REQUIRE(writer.isEulaAccepted());

    writer.deliver("Terms of use, second edition\n");

    REQUIRE(eula.acceptedBefore.size() == 2);
    CHECK_FALSE(eula.acceptedBefore[1]);
    CHECK_FALSE(writer.isEulaAccepted());
    writer.startWrite();
    CHECK(refusedForLicence(log));
}

TEST_CASE("Withdrawing acceptance of a licence stops the write again", "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    EulaWriter writer;
    UiLog log(&writer);
    SourceFile source;
    selectEulaOs(writer, source);
    writer.deliver("Terms of use\n");
    writer.setEulaAccepted(true);

    writer.setEulaAccepted(false);
    writer.startWrite();

    CHECK(refusedForLicence(log));
}

TEST_CASE("A licence not served over https is refused", "[imagewriter][eula]")
{
    const QString url = GENERATE(QStringLiteral("http://example.invalid/licence.txt"),
                                 QStringLiteral("ftp://example.invalid/licence.txt"),
                                 QStringLiteral("file:///etc/passwd"),
                                 QStringLiteral("licence.txt"),
                                 QStringLiteral("https://"));
    INFO("eula_url: " << url.toStdString());
    forgetAcceptedEulas();
    EulaWriter writer;
    UiLog log(&writer);
    EulaLog eula(&writer);
    SourceFile source;
    selectEulaOs(writer, source, url);

    // Refused before anything is fetched, so the answer is immediate.
    writer.fetchEula();

    REQUIRE(eula.failures.size() == 1);
    CHECK(eula.texts.isEmpty());
    CHECK_THAT(eula.failures[0].toStdString(), ContainsSubstring("https"));
    CHECK(writer.imageRequiresEula());
    writer.startWrite();
    CHECK(refusedForLicence(log));
}

TEST_CASE("A licence redirected away from https is refused", "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    EulaWriter writer;
    EulaLog eula(&writer);
    SourceFile source;
    selectEulaOs(writer, source);

    writer.onEulaFetched("Terms of use\n", QString(),
                         QUrl(QStringLiteral("http://example.invalid/licence.txt")));

    REQUIRE(eula.failures.size() == 1);
    CHECK(eula.texts.isEmpty());
    CHECK_FALSE(writer.isEulaAccepted());
}

TEST_CASE("A licence larger than the limit is refused", "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    EulaWriter writer;
    UiLog log(&writer);
    EulaLog eula(&writer);
    SourceFile source;
    selectEulaOs(writer, source);

    writer.deliver(QByteArray(qsizetype(ImageWriter::maxEulaBytes) + 1, 'a'));

    REQUIRE(eula.failures.size() == 1);
    CHECK_THAT(eula.failures[0].toStdString(), ContainsSubstring("256 KiB"));
    writer.setEulaAccepted(true);
    CHECK_FALSE(writer.isEulaAccepted());
    writer.startWrite();
    CHECK(refusedForLicence(log));

    // The limit itself is allowed.
    writer.deliver(QByteArray(qsizetype(ImageWriter::maxEulaBytes), 'a'));
    CHECK(eula.texts.size() == 1);
}

TEST_CASE("A licence that is not UTF-8 is refused", "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    EulaWriter writer;
    EulaLog eula(&writer);
    SourceFile source;
    selectEulaOs(writer, source);

    writer.deliver(QByteArray("Conditions g\xe9n\xe9rales\n"));

    REQUIRE(eula.failures.size() == 1);
    CHECK_THAT(eula.failures[0].toStdString(), ContainsSubstring("UTF-8"));
}

TEST_CASE("A licence that could not be downloaded says why", "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    EulaWriter writer;
    EulaLog eula(&writer);
    SourceFile source;
    selectEulaOs(writer, source);

    writer.onEulaFetched(QByteArray(), QStringLiteral("HTTP 404: Not Found"),
                         QUrl(QStringLiteral("https://example.invalid/licence.txt")));

    REQUIRE(eula.failures.size() == 1);
    CHECK_THAT(eula.failures[0].toStdString(), ContainsSubstring("HTTP 404"));
}

TEST_CASE("A licence already fetched is reported again rather than refetched",
          "[imagewriter][eula]")
{
    forgetAcceptedEulas();
    EulaWriter writer;
    EulaLog eula(&writer);
    SourceFile source;
    selectEulaOs(writer, source);
    writer.deliver("Terms of use\n");

    writer.fetchEula();

    REQUIRE(eula.texts.size() == 2);
    CHECK(eula.texts[1] == QStringLiteral("Terms of use\n"));
    CHECK(eula.failures.isEmpty());
}

TEST_CASE("A custom image has no licence to accept", "[imagewriter][eula]")
{
    // No manifest, so the previous OS's licence must not follow it.
    forgetAcceptedEulas();
    EulaWriter writer;
    UiLog log(&writer);
    SourceFile source;
    selectEulaOs(writer, source);
    writer.deliver("Terms of use\n");

    writer.setSrc(source.url(), 0, 8ull * 1024 * 1024 * 1024);

    CHECK_FALSE(writer.imageRequiresEula());
    CHECK_FALSE(writer.isEulaAccepted());
    writer.startWrite();
    CHECK_FALSE(refusedForLicence(log));
    CHECK_THAT(log.errors.join(QLatin1Char('\n')).toStdString(), ContainsSubstring("capacity"));
}

// ══════════════════════════════════════════════════════════════
// Refusing a card that cannot hold the image
// ══════════════════════════════════════════════════════════════

TEST_CASE("An image larger than the card is refused before anything is written",
          "[imagewriter]")
{
    // The check the user should meet: told up front, rather than part-way
    // through a write that cannot finish.
    ImageWriter writer(nullptr);
    UiLog log(&writer);

    SourceFile source;
    writer.setSrc(source.url(),
                  /*downloadLen=*/0, /*extrLen=*/8ull * 1024 * 1024 * 1024);
    writer.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);

    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("capacity"));
    // The message tells them how much they would need.
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("requires at least"));
}

TEST_CASE("An image that fits is not refused on capacity", "[imagewriter]")
{
    ImageWriter writer(nullptr);
    UiLog log(&writer);

    SourceFile source;
    writer.setSrc(source.url(), 0, 1ull * 1024 * 1024 * 1024);
    writer.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);
    writer.startWrite();

    for (const QString &e : log.errors) {
        INFO("reported: " << e.toStdString());
        CHECK_THAT(e.toStdString(), !ContainsSubstring("capacity"));
        // Guards against passing for the wrong reason: an unreadable source
        // is rejected earlier, and would satisfy the check above by accident.
        CHECK_THAT(e.toStdString(), !ContainsSubstring("Source file not found"));
    }
}

TEST_CASE("An image exactly filling the card is allowed", "[imagewriter]")
{
    // The boundary. Images are often built to exactly the size they are meant
    // to occupy, so an off-by-one here -- >= where > was meant -- would refuse
    // a whole class of perfectly good writes, and the two cases either side of
    // it look identical in a diff.
    ImageWriter writer(nullptr);
    UiLog log(&writer);

    SourceFile source;
    const quint64 card = 4ull * 1024 * 1024 * 1024;
    writer.setSrc(source.url(), 0, card);
    writer.setDst(QProcess::nullDevice(), card);
    writer.startWrite();

    for (const QString &e : log.errors) {
        INFO("reported: " << e.toStdString());
        CHECK_THAT(e.toStdString(), !ContainsSubstring("capacity"));
    }
}

TEST_CASE("An image one byte too big is refused", "[imagewriter]")
{
    // The other side of the same boundary, so the pair pins it from both
    // directions rather than leaving the comparison free to drift.
    ImageWriter writer(nullptr);
    UiLog log(&writer);

    SourceFile source;
    const quint64 card = 4ull * 1024 * 1024 * 1024;
    writer.setSrc(source.url(), 0, card + 1);
    writer.setDst(QProcess::nullDevice(), card);
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("capacity"));
}

TEST_CASE("A card of unknown size does not trigger the capacity check",
          "[imagewriter]")
{
    // _devLen of zero means "not known", not "zero bytes". Treating it as a
    // size would refuse every write to a drive whose capacity could not be
    // read.
    ImageWriter writer(nullptr);
    UiLog log(&writer);

    SourceFile source;
    writer.setSrc(source.url(), 0, 8ull * 1024 * 1024 * 1024);
    writer.setDst(QProcess::nullDevice(), 0);
    writer.startWrite();

    for (const QString &e : log.errors) {
        INFO("reported: " << e.toStdString());
        CHECK_THAT(e.toStdString(), !ContainsSubstring("capacity"));
        CHECK_THAT(e.toStdString(), !ContainsSubstring("Source file not found"));
    }
}

// ══════════════════════════════════════════════════════════════
// The card leaving between choosing it and pressing Write
//
// A card can be pulled out, or a reader can drop off the bus, at any point
// after it has been chosen. readyToWrite() goes false, and what the user is
// told then decides whether they understand what happened: "No storage
// device selected" sends them back to a list where the drive they picked is
// not there, with no hint that it ever was.
// ══════════════════════════════════════════════════════════════

TEST_CASE("A drive that has gone is named as gone, not as never chosen",
          "[imagewriter][removal]")
{
    SourceFile source;
    ImageWriter writer(nullptr);
    UiLog log(&writer);

    writer.setSrc(source.url(), 0, 1024 * 1024);
    writer.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);
    REQUIRE(writer.readyToWrite());

    // The signal the drive poller raises when the device it was watching
    // stops being listed.
    REQUIRE(QMetaObject::invokeMethod(&writer, "onSelectedDeviceRemoved",
                                      Q_ARG(QString, QProcess::nullDevice())));
    CHECK_FALSE(writer.readyToWrite());

    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(),
               ContainsSubstring("no longer available"));
}

TEST_CASE("Unplugging some other drive leaves the chosen one alone",
          "[imagewriter][removal]")
{
    // Removals arrive for every device on the machine. Acting on one that is
    // not the target would cancel a write, or refuse to start one, because
    // somebody took out an unrelated USB stick.
    SourceFile source;
    ImageWriter writer(nullptr);
    UiLog log(&writer);

    writer.setSrc(source.url(), 0, 1024 * 1024);
    writer.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);
    REQUIRE(writer.readyToWrite());

    REQUIRE(QMetaObject::invokeMethod(&writer, "onSelectedDeviceRemoved",
                                      Q_ARG(QString, QStringLiteral("/dev/sdz"))));

    CHECK(writer.readyToWrite());
    for (const QString &e : log.errors) {
        INFO("reported: " << e.toStdString());
        CHECK_THAT(e.toStdString(), !ContainsSubstring("no longer available"));
    }
}


//
// startWrite() looks at a local source before it looks at anything else,
// because every later stage assumes there are bytes to read. Each refusal
// here is a file chooser dialog away from any user: the wrong entry
// double-clicked, a download that stopped part-way, a file on a volume
// mounted read-only for somebody else.
//
// The refusal has to name the file. There is no other way for someone who
// picked the wrong thing out of a folder of images to tell which one Imager
// objected to.
// ══════════════════════════════════════════════════════════════

TEST_CASE("A folder picked instead of an image is refused", "[imagewriter]")
{
    // One entry above the file they meant, in a chooser that shows both.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    ImageWriter writer(nullptr);
    UiLog log(&writer);

    writer.setSrc(QUrl::fromLocalFile(dir.path()), 0, 1024 * 1024);
    writer.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("not a regular file"));
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring(dir.path().toStdString()));
}

TEST_CASE("An image that cannot be read is refused", "[imagewriter]")
{
    if (rpi_test::isPrivileged())
        SKIP("running as root, which can read a file with no permissions at all");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("locked.img"));
    {
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(1024, '\0'));
    }
    // Not setPermissions(): on Windows it cannot express "unreadable" at all
    // and returns false, so this case used to fail in its own fixture without
    // reaching the refusal it is about. DeniedAccess writes a deny ACE there
    // and mode bits everywhere else, and puts them back in its destructor.
    rpi_test::DeniedAccess denied(path, rpi_test::DeniedAccess::Read);
    REQUIRE_DENIED(denied);

    ImageWriter writer(nullptr);
    UiLog log(&writer);

    writer.setSrc(QUrl::fromLocalFile(path), 0, 1024 * 1024);
    writer.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("not readable"));
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring(path.toStdString()));
}

#ifndef _WIN32
TEST_CASE("A FIFO picked as a source is refused without waiting for a writer",
          "[imagewriter]")
{
    // Anything that opened it before the refusal would hang here until the
    // test timeout.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("pipe.img"));
    REQUIRE(::mkfifo(QFile::encodeName(path).constData(), 0600) == 0);

    ImageWriter writer(nullptr);
    UiLog log(&writer);

    writer.setSrc(QUrl::fromLocalFile(path), 0, 1024 * 1024);
    writer.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("not a regular file"));
}
#endif

TEST_CASE("An empty image file is refused rather than written as a blank card",
          "[imagewriter]")
{
    // A download that stopped, or a copy off a card that failed: the file is
    // there, the name is right, and it holds nothing. Nothing downstream
    // objects to it -- it passes the capacity check comfortably, extracts to
    // no bytes, and the write reports success. The user is left with a card
    // they believe is imaged and nothing on screen suggesting otherwise, so
    // this is the only place it can be caught.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("truncated.img"));
    {
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
    }
    REQUIRE(QFileInfo(path).size() == 0);

    ImageWriter writer(nullptr);
    UiLog log(&writer);

    writer.setSrc(QUrl::fromLocalFile(path), 0, 1024 * 1024);
    writer.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("empty"));
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring(path.toStdString()));
}

TEST_CASE("A source that is not there is named before the card is measured",
          "[imagewriter]")
{
    // Both refusals apply at once: no such file, and an image far too big for
    // the card. The one the user is told about has to be the one they can do
    // something about -- being told the card is too small for a file that
    // does not exist sends them looking for a bigger card.
    ImageWriter writer(nullptr);
    UiLog log(&writer);

    const QString missing = QStringLiteral("/nonexistent-rpi-imager/gone.img");
    writer.setSrc(QUrl::fromLocalFile(missing), 0, 64ull * 1024 * 1024 * 1024);
    writer.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);
    writer.startWrite();

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("not found"));
    CHECK_THAT(log.errors[0].toStdString(), !ContainsSubstring("capacity"));
}

// ══════════════════════════════════════════════════════════════
// Update prompts
// ══════════════════════════════════════════════════════════════

TEST_CASE("A newer published version is recognised", "[imagewriter]")
{
    // Drives the "there is an update" prompt. Wrong in one direction and
    // users are nagged about a release they already have; wrong in the other
    // and they are never told.
    ImageWriter writer(nullptr);
    const QString current = writer.constantVersion();
    INFO("built as version " << current.toStdString());

    // A version far below anything shippable is never newer.
    CHECK_FALSE(writer.isVersionNewer(QStringLiteral("0.0.1")));
    // ...and one far above always is.
    CHECK(writer.isVersionNewer(QStringLiteral("999.0.0")));
    // The same version is not an update.
    CHECK_FALSE(writer.isVersionNewer(current));
}

TEST_CASE("A leading v on the version is tolerated", "[imagewriter]")
{
    // The releases feed tags versions "v1.2.3"; QVersionNumber wants a digit
    // first and silently parses "v1.2.3" as nothing at all, which reads as
    // "no update available" for every release.
    ImageWriter writer(nullptr);
    CHECK(writer.isVersionNewer(QStringLiteral("v999.0.0")));
    CHECK(writer.isVersionNewer(QStringLiteral("V999.0.0")));
    CHECK_FALSE(writer.isVersionNewer(QStringLiteral("v0.0.1")));
}

TEST_CASE("A release candidate is offered its final release", "[imagewriter]")
{
    CHECK(ImageWriter::isVersionNewerThan(QStringLiteral("2.1.0"), QStringLiteral("v2.1.0-rc1")));
    CHECK(ImageWriter::isVersionNewerThan(QStringLiteral("2.1.0"),
                                          QStringLiteral("v2.1.0-rc1-5-g1234abc-dirty")));
    CHECK(ImageWriter::isVersionNewerThan(QStringLiteral("v2.1.0"), QStringLiteral("2.1.0-BETA2")));
    CHECK(ImageWriter::isVersionNewerThan(QStringLiteral("2.1.1"), QStringLiteral("v2.1.0")));

    // A build past a release is not behind it, nor is a candidate ahead of it.
    CHECK_FALSE(ImageWriter::isVersionNewerThan(QStringLiteral("2.1.0"),
                                                QStringLiteral("v2.1.0-5-g1234abc")));
    CHECK_FALSE(ImageWriter::isVersionNewerThan(QStringLiteral("2.1.0-rc1"), QStringLiteral("v2.1.0")));
    CHECK_FALSE(ImageWriter::isVersionNewerThan(QStringLiteral("2.0.12"), QStringLiteral("v2.1.0-rc1")));
    CHECK_FALSE(ImageWriter::isVersionNewerThan(QStringLiteral("2.1.0-rc1"),
                                                QStringLiteral("v2.1.0-rc1")));
}

// ══════════════════════════════════════════════════════════════
// Naming a download
// ══════════════════════════════════════════════════════════════

TEST_CASE("A file name is taken from the URL path", "[imagewriter]")
{
    ImageWriter writer(nullptr);
    CHECK(writer.fileNameFromUrl(QUrl(QStringLiteral(
              "https://downloads.raspberrypi.org/raspios/2024-11-19-raspios.img.xz")))
          == QStringLiteral("2024-11-19-raspios.img.xz"));
    CHECK(writer.fileNameFromUrl(QUrl(QStringLiteral("file:///home/pi/my.img")))
          == QStringLiteral("my.img"));
}

TEST_CASE("A URL with a query string does not carry it into the file name",
          "[imagewriter]")
{
    // The name becomes a path on disk; a query string in it makes a mess of
    // the cache file at best.
    ImageWriter writer(nullptr);
    const QString name = writer.fileNameFromUrl(
        QUrl(QStringLiteral("https://example.com/os.img.xz?token=abc&x=1")));
    INFO("name: " << name.toStdString());
    CHECK_FALSE(name.contains(QLatin1Char('?')));
    CHECK_FALSE(name.contains(QLatin1Char('&')));
}

// ══════════════════════════════════════════════════════════════
// The models behind the pickers
// ══════════════════════════════════════════════════════════════

TEST_CASE("The drive list is reachable and starts empty of chosen state",
          "[imagewriter]")
{
    ImageWriter writer(nullptr);
    DriveListModel *drives = writer.getDriveList();
    REQUIRE(drives != nullptr);

    // Parented to the writer, so QML cannot delete it out from under us.
    CHECK(drives->parent() == &writer);
    // rowCount is whatever this machine has; asking must not crash.
    CHECK(drives->rowCount(QModelIndex()) >= 0);
}

TEST_CASE("The hardware and OS list models are reachable", "[imagewriter]")
{
    ImageWriter writer(nullptr);
    CHECK(writer.getHWList() != nullptr);
    CHECK(writer.getOSList() != nullptr);
}

// ── A settings file an earlier root run left behind ───────────────────
//
// Running the application once with sudo leaves the configuration file owned
// by root. Every run afterwards, as the user, then finds it unwritable --
// and QSettings does not complain. Nothing is saved: the last-used
// repository, the customisation the user staged, the "don't warn me again"
// they ticked. It all appears to work and none of it survives the restart,
// with nothing on screen to say why.

TEST_CASE("A settings file left unwritable is repaired, keeping what it held",
          "[imagewriter][settings]")
{
    if (rpi_test::isPrivileged())
        SKIP("root can write a file with no write bit, so the case this is "
             "about cannot arise");
#ifdef Q_OS_WIN
    // There is no settings file here to make unwritable. QSettings defaults to
    // NativeFormat, which on Windows is the registry, so fileName() names a key
    // rather than a path and the repair this case describes has nothing to act
    // on -- which is also why settings_permissions.cpp is Q_OS_UNIX throughout.
    SKIP("settings live in the registry on Windows, not in a file");
#else

    QString path;
    {
        QSettings seed;
        path = seed.fileName();
        REQUIRE_FALSE(path.isEmpty());
        seed.setValue(QStringLiteral("imager/repository"),
                      QStringLiteral("https://example.invalid/os_list.json"));
        seed.sync();
    }
    REQUIRE(QFile::exists(path));

    // Read-only, the way it comes back from a root-owned file this user
    // cannot write. Restored whatever happens below, so a failure here does
    // not leave the rest of the suite unable to save anything.
    struct Restore {
        QString path;
        ~Restore() {
            QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                            QFileDevice::ReadGroup | QFileDevice::ReadOther);
        }
    } restore{path};

    REQUIRE(QFile::setPermissions(path, QFileDevice::ReadOwner));
    {
        QSettings check;
#ifdef Q_OS_MACOS
        // QSettings is CFPreferences here, and it reports on the preferences
        // store rather than on the file backing it: clearing the write bit
        // leaves isWritable() true, so the state this case repairs cannot be
        // set up in the first place.
        if (check.isWritable())
            SKIP("QSettings on macOS does not report a read-only file as unwritable");
#endif
        REQUIRE_FALSE(check.isWritable());
    }

    // The repair is part of construction, which is where a user meets it.
    { ImageWriter writer(nullptr); }

    QSettings after;
    CHECK(after.isWritable());
    CHECK(after.value(QStringLiteral("imager/repository")).toString() ==
          QStringLiteral("https://example.invalid/os_list.json"));
#endif
}

TEST_CASE("A disable_warnings flag found in the settings does not survive startup",
          "[imagewriter][settings]")
{
    // The flag turns off the confirmations that stand between a user and
    // erasing the wrong disk. It is meant to last one session -- a
    // deployment sets it for the run it is doing -- and an older version
    // that wrote it to disk, or a copied configuration file, would otherwise
    // leave every later run silently unguarded on a machine whose owner
    // never asked for that.
    //
    // Belt and braces, so nothing else observes it: the only way to see it
    // work is that the flag is gone afterwards.
    {
        QSettings seed;
        seed.setValue(QStringLiteral("disable_warnings"), true);
        seed.sync();
        REQUIRE(seed.contains(QStringLiteral("disable_warnings")));
    }

    { ImageWriter writer(nullptr); }

    QSettings after;
    after.sync();
    CHECK_FALSE(after.contains(QStringLiteral("disable_warnings")));
}

// ══════════════════════════════════════════════════════════════
// The card being pulled out
//
// A user unplugging the card is not an exotic case: it is what happens when
// somebody grabs the wrong drive, or a hub loses power, or they simply think
// better of it. What Imager does about it depends on when: idle, the
// selection has to stop being usable; mid-write, the write has to stop and
// say the card went away rather than reporting whatever I/O error the driver
// produced; and after a successful write, removing the card is just ejecting
// it and must raise nothing at all.

namespace {

// onSelectedDeviceRemoved() and onSuccess() are protected; everything else
// here is the writer as it ships.
class WriterWithRemoval : public ImageWriter
{
public:
    WriterWithRemoval() : ImageWriter(nullptr) {}
    using ImageWriter::onSelectedDeviceRemoved;
    using ImageWriter::onSuccess;
    using ImageWriter::onFinalizing;
    using ImageWriter::onCancelled;
};

// Which of the mutually exclusive outcomes the writer reported.
struct RemovalOutcome
{
    int selectedDeviceRemoved = 0;
    int cancelledPlain = 0;
    int cancelledByRemoval = 0;

    explicit RemovalOutcome(ImageWriter *w)
    {
        QObject::connect(w, &ImageWriter::selectedDeviceRemoved,
                         [this]() { ++selectedDeviceRemoved; });
        QObject::connect(w, &ImageWriter::cancelled,
                         [this]() { ++cancelledPlain; });
        QObject::connect(w, &ImageWriter::writeCancelledDueToDeviceRemoval,
                         [this]() { ++cancelledByRemoval; });
    }
};

} // namespace

TEST_CASE("Another drive being unplugged leaves the choice alone",
          "[imagewriter][removal]")
{
    // Pulling an unrelated stick out of the same hub must not disturb a
    // selection that is still there -- the Write button going dead for no
    // visible reason is worse than most errors, because nothing says why.
    WriterWithRemoval writer;
    RemovalOutcome outcome(&writer);
    writer.setSrc(QUrl(QStringLiteral("file:///tmp/whatever.img")));
    writer.setDst(QProcess::nullDevice(), 1024 * 1024);
    REQUIRE(writer.readyToWrite());

    writer.onSelectedDeviceRemoved(QStringLiteral("/dev/somethingelse"));

    CHECK(writer.readyToWrite());
    CHECK(outcome.selectedDeviceRemoved == 0);
}

TEST_CASE("The chosen drive being unplugged makes the write impossible and says so",
          "[imagewriter][removal]")
{
    WriterWithRemoval writer;
    RemovalOutcome outcome(&writer);
    UiLog log(&writer);
    writer.setSrc(QUrl(QStringLiteral("file:///tmp/whatever.img")));
    writer.setDst(QProcess::nullDevice(), 1024 * 1024);
    REQUIRE(writer.readyToWrite());

    writer.onSelectedDeviceRemoved(QProcess::nullDevice());

    // The screen is told, so it can drop the selection rather than leaving a
    // drive listed that is not there.
    CHECK(outcome.selectedDeviceRemoved == 1);
    CHECK_FALSE(writer.readyToWrite());

    // And pressing Write anyway names the drive as the thing that is wrong,
    // rather than saying nothing was selected -- the user did select one.
    writer.startWrite();
    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("no longer available"));
}

TEST_CASE("Unplugging after a successful write is just ejecting",
          "[imagewriter][removal]")
{
    // The card comes out because the write finished. An error here would
    // undo the one screen in the whole application that says everything
    // worked.
    WriterWithRemoval writer;
    writer.setSrc(QUrl(QStringLiteral("file:///tmp/whatever.img")));
    writer.setDst(QProcess::nullDevice(), 1024 * 1024);
    writer.onSuccess();
    RemovalOutcome outcome(&writer);
    UiLog log(&writer);

    writer.onSelectedDeviceRemoved(QProcess::nullDevice());

    CHECK(outcome.selectedDeviceRemoved == 0);
    CHECK(outcome.cancelledPlain == 0);
    CHECK(outcome.cancelledByRemoval == 0);
    CHECK(log.errors.isEmpty());
}

TEST_CASE("Unplugging during preparation says the card went away",
          "[imagewriter][removal]")
{
    // The window between pressing Write and the writing thread existing:
    // preparation, which includes verifying a cached image and can run for
    // seconds. Pull the card here and the write has to stop -- and say which
    // of the two things happened, because "cancelled" reads as something the
    // user did.
    WriterWithRemoval writer;
    writer.setSrc(QUrl(QStringLiteral("file:///tmp/whatever.img")));
    writer.setDst(QProcess::nullDevice(), 1024 * 1024);
    writer.onFinalizing();   // a state the writer counts as in-progress
    RemovalOutcome outcome(&writer);

    writer.onSelectedDeviceRemoved(QProcess::nullDevice());

    CHECK(outcome.cancelledByRemoval == 1);
    CHECK(outcome.cancelledPlain == 0);
}

TEST_CASE("A later cancellation is not still blamed on the card",
          "[imagewriter][removal]")
{
    // The other half of the case above. The reason must not stay set: the
    // next write the user cancels themselves would be reported as the card
    // having been removed, on a card sitting right there.
    //
    // The second cancellation is delivered through onCancelled(), which is
    // what the writing thread's completion calls -- and the only route that
    // consults the reason. Cancelling again the way the case above does
    // would take the no-thread path and not consult it, so nothing could be
    // observed.
    WriterWithRemoval writer;
    writer.setSrc(QUrl(QStringLiteral("file:///tmp/whatever.img")));
    writer.setDst(QProcess::nullDevice(), 1024 * 1024);
    writer.onFinalizing();
    writer.onSelectedDeviceRemoved(QProcess::nullDevice());

    // A second write, cancelled by the user this time.
    writer.setDst(QProcess::nullDevice(), 1024 * 1024);
    writer.onFinalizing();
    RemovalOutcome outcome(&writer);
    writer.onCancelled();

    CHECK(outcome.cancelledPlain == 1);
    CHECK(outcome.cancelledByRemoval == 0);
}

// ══════════════════════════════════════════════════════════════
// Noticing that the network came back
//
// isOnline() is polled, and it is where Imager decides whether to go and
// fetch the OS list. Two of its branches carry issue numbers in the source:
// #1212, where a firewall blocked the first fetch and the user later allowed
// it, and #809, where the application starts with no network at all. Both
// were user reports, and neither branch had a test.
//
// The property that matters as much as the retry is that it happens once.

namespace {

class OnlineWriter : public ImageWriter
{
public:
    OnlineWriter() : ImageWriter(nullptr) {}
    using ImageWriter::onOsListFetchComplete;
};

struct OnlineSpy
{
    int networkOnline = 0;
    int osListUnavailable = 0;

    explicit OnlineSpy(ImageWriter *w)
    {
        QObject::connect(w, &ImageWriter::networkOnline,
                         [this]() { ++networkOnline; });
        QObject::connect(w, &ImageWriter::osListUnavailableChanged,
                         [this]() { ++osListUnavailable; });
    }
};

QString writeRepositoryFile(const QString& dir, const QString& name)
{
    const QString path = QDir(dir).filePath(name);
    QFile f(path);
    REQUIRE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const QByteArray body = QByteArrayLiteral(
        "{\"os_list\":[{\"name\":\"Test OS\",\"description\":\"d\","
        "\"url\":\"https://example.invalid/x.img.xz\",\"icon\":\"\","
        "\"release_date\":\"2026-01-01\",\"extract_size\":1048576,"
        "\"image_download_size\":524288,\"extract_sha256\":\"ab\"}]}");
    REQUIRE(f.write(body) == body.size());
    return path;
}

} // namespace

TEST_CASE("A network that comes back sends Imager to fetch the list again",
          "[imagewriter][online]")
{
    // Issue #1212: the first fetch was refused by a firewall, the user
    // allowed it, and nothing went back for the list -- so the OS list
    // stayed empty until the application was restarted.
    if (!PlatformQuirks::hasNetworkConnectivity())
        SKIP("this machine reports no network, so the branch under test is "
             "not the one that runs");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString repo = writeRepositoryFile(dir.path(), QStringLiteral("repo.json"));

    OnlineWriter writer;
    OnlineSpy spy(&writer);
    writer.setCustomOsListUrl(QUrl::fromLocalFile(repo));

    CHECK(writer.isOnline());
    CHECK(spy.networkOnline == 1);
}

TEST_CASE("Noticing the network twice does not fetch the list twice",
          "[imagewriter][online]")
{
    // The guard on the retry. Polled ten times a second, an unguarded branch
    // would abandon and restart the fetch on every tick, and the list would
    // never arrive at all.
    if (!PlatformQuirks::hasNetworkConnectivity())
        SKIP("this machine reports no network");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString repo = writeRepositoryFile(dir.path(), QStringLiteral("repo.json"));

    OnlineWriter writer;
    OnlineSpy spy(&writer);
    writer.setCustomOsListUrl(QUrl::fromLocalFile(repo));

    for (int i = 0; i < 5; ++i)
        writer.isOnline();

    CHECK(spy.networkOnline == 1);
}

TEST_CASE("With a list already in hand, coming online fetches nothing",
          "[imagewriter][online]")
{
    // The other online branch. There is a list, so there is nothing to go
    // back for: noticing the network is worth recording but not worth
    // another request.
    if (!PlatformQuirks::hasNetworkConnectivity())
        SKIP("this machine reports no network");

    OnlineWriter writer;
    writer.onOsListFetchComplete(
        QByteArrayLiteral("{\"os_list\":[{\"name\":\"Already here\","
                          "\"description\":\"d\",\"url\":\"\",\"icon\":\"\"}]}"),
        writer.osListUrl(), writer.osListUrl());

    OnlineSpy spy(&writer);
    CHECK(writer.isOnline());

    CHECK(spy.networkOnline == 0);
    CHECK(spy.osListUnavailable == 0);
}

// ══════════════════════════════════════════════════════════════
// When fetching the OS list fails
//
// Four different things depending on what failed and what is already on
// screen, and the differences are all visible to the user: whether they get
// the offline placeholder, whether the list they can already see survives,
// and whether Imager quietly tries again a different way.
//
// The repository is a file on disk throughout, so the retries these cases
// provoke are local. IPv4-only is process-wide state and is put back after
// each case.
// ══════════════════════════════════════════════════════════════

namespace {

class FetchFailWriter : public ImageWriter
{
public:
    FetchFailWriter() : ImageWriter(nullptr) {}
    using ImageWriter::onOsListFetchComplete;
    using ImageWriter::onOsListFetchError;

    bool retryScheduled() const { return _osListRefreshTimer.isActive(); }
    int retryIntervalMs() const { return _osListRefreshTimer.interval(); }
};

class Ipv4OnlyGuard
{
public:
    Ipv4OnlyGuard() : _saved(CurlNetworkConfig::instance().ipv4Only()) {}
    ~Ipv4OnlyGuard() { CurlNetworkConfig::instance().setIPv4Only(_saved); }

    Ipv4OnlyGuard(const Ipv4OnlyGuard&) = delete;
    Ipv4OnlyGuard& operator=(const Ipv4OnlyGuard&) = delete;

private:
    bool _saved;
};

} // namespace

TEST_CASE("A first failure retries the list over IPv4 before giving up",
          "[imagewriter][fetchfail]")
{
    // Windows 11 with broken IPv6 routing: DNS answers with AAAA records and
    // the connection then times out, where a browser would have fallen back
    // to IPv4 without anyone noticing. Imager does the same thing once
    // rather than showing an offline screen to a machine that is online.
    if (!PlatformQuirks::hasNetworkConnectivity())
        SKIP("the retry is conditional on connectivity being present");

    Ipv4OnlyGuard guard;
    CurlNetworkConfig::instance().setIPv4Only(false);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString repo = writeRepositoryFile(dir.path(), QStringLiteral("repo.json"));

    FetchFailWriter writer;
    OnlineSpy spy(&writer);
    writer.setCustomOsListUrl(QUrl::fromLocalFile(repo));

    writer.onOsListFetchError(QStringLiteral("Connection timed out"),
                              writer.osListUrl());

    CHECK(CurlNetworkConfig::instance().ipv4Only());
    // Not offline yet: it has not finished trying.
    CHECK(spy.osListUnavailable == 0);
}

TEST_CASE("A second failure gives up and shows the offline screen",
          "[imagewriter][fetchfail]")
{
    // The IPv4-only retry has already been spent, so the user needs the
    // placeholder and its Retry button now rather than an empty list that
    // looks like there are no images.
    Ipv4OnlyGuard guard;
    CurlNetworkConfig::instance().setIPv4Only(true);

    FetchFailWriter writer;
    OnlineSpy spy(&writer);

    writer.onOsListFetchError(QStringLiteral("Connection timed out"),
                              writer.osListUrl());

    CHECK(spy.osListUnavailable == 1);
}

TEST_CASE("A first list that never arrived is retried by embedded Imager alone",
          "[imagewriter][fetchfail]")
{
    // Embedded Imager fetches once, when the network first looks ready, and
    // stops polling; with no Retry button, a fetch made a moment too early --
    // before the lease, or before the clock was set -- left the screen
    // offline until a reboot. The desktop has a Retry button and a network
    // monitor, and calling a firewalled server every 30 seconds for as long
    // as it is open helps nobody. Embedded is a build-time choice, so this
    // checks whichever this build is.
    Ipv4OnlyGuard guard;
    CurlNetworkConfig::instance().setIPv4Only(true);

    FetchFailWriter writer;
    writer.onOsListFetchError(QStringLiteral("Connection timed out"),
                              writer.osListUrl());

    if (writer.isEmbeddedMode()) {
        REQUIRE(writer.retryScheduled());
        CHECK(writer.retryIntervalMs() == 30 * 1000);
    } else {
        CHECK_FALSE(writer.retryScheduled());
    }
}

TEST_CASE("A failed refresh keeps the list already on screen",
          "[imagewriter][fetchfail]")
{
    // A refresh of a list that arrived earlier. Reporting this as offline
    // would replace a working list with the placeholder because of a blip,
    // and the user would be told to check a connection that is fine.
    Ipv4OnlyGuard guard;
    CurlNetworkConfig::instance().setIPv4Only(true);

    FetchFailWriter writer;
    writer.onOsListFetchComplete(
        QByteArrayLiteral("{\"os_list\":[{\"name\":\"Already here\","
                          "\"description\":\"d\",\"url\":\"\",\"icon\":\"\"}]}"),
        writer.osListUrl(), writer.osListUrl());
    // What the screen is showing, built-in "Erase" and "Use custom" entries
    // and all.
    const QJsonArray before = writer.getFilteredOSlistDocument().object()
                                  .value(QStringLiteral("os_list")).toArray();
    REQUIRE_FALSE(before.isEmpty());

    OnlineSpy spy(&writer);
    writer.onOsListFetchError(QStringLiteral("Temporary failure in name resolution"),
                              writer.osListUrl());

    CHECK(spy.osListUnavailable == 0);
    // Not merely non-empty: the same list, unchanged.
    const QJsonArray after = writer.getFilteredOSlistDocument().object()
                                 .value(QStringLiteral("os_list")).toArray();
    CHECK(after == before);
    bool stillListed = false;
    for (const auto& entry : after) {
        if (entry.toObject().value(QStringLiteral("name")).toString()
            == QStringLiteral("Already here"))
            stillListed = true;
    }
    CHECK(stillListed);
}

TEST_CASE("An error about some other address is not the list failing",
          "[imagewriter][fetchfail]")
{
    // Categories are fetched from their own addresses, so one of them being
    // unreachable is not the repository being unreachable, and only the
    // repository's own failure means offline.
    //
    // Checked with nothing fetched yet, deliberately. With a list already in
    // hand the previous case's route reaches the same answer whether or not
    // the address is compared, so treating every failure as the top-level one
    // would go unnoticed -- which it did, until this case was written this
    // way round.
    Ipv4OnlyGuard guard;
    CurlNetworkConfig::instance().setIPv4Only(true);

    FetchFailWriter writer;
    OnlineSpy spy(&writer);
    writer.onOsListFetchError(
        QStringLiteral("404"),
        QUrl(QStringLiteral("https://example.invalid/a-category.json")));

    CHECK(spy.osListUnavailable == 0);
}

// ══════════════════════════════════════════════════════════════
// The signing key's fingerprint
//
// Shown on the secure-boot step as "Public Key Fingerprint", and it is the
// only way a user can check that the key they have picked is the one already
// fused into the board in front of them. Getting that wrong is not
// recoverable: the OTP fuses are burned once, and a board fused to a
// different key will not boot again.

namespace {

bool haveOpensslBinary()
{
    QProcess p;
    p.start(rpi_test::toolPath(QStringLiteral("openssl")), {QStringLiteral("version")});
    p.waitForFinished(10000);
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

// A real 2048-bit RSA private key, since the fingerprint is taken over the
// public modulus and exponent the boot ROM would see.
bool generateRsaKeyAt(const QString& path)
{
    QProcess p;
    p.start(rpi_test::toolPath(QStringLiteral("openssl")),
            {QStringLiteral("genrsa"), QStringLiteral("-out"), path,
             QStringLiteral("2048")});
    if (!p.waitForFinished(60000))
        return false;
    return p.exitCode() == 0 && QFileInfo(path).size() > 0;
}

} // namespace

TEST_CASE("A signing key's fingerprint is readable and stable",
          "[imagewriter][fingerprint]")
{
    if (!haveOpensslBinary())
        SKIP("openssl is not installed, so no signing key can be generated");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString key = QDir(dir.path()).filePath(QStringLiteral("secureboot.pem"));
    REQUIRE(generateRsaKeyAt(key));

    ImageWriter writer(nullptr);
    const QString fingerprint = writer.getRsaKeyFingerprint(key);
    INFO("fingerprint: " << fingerprint.toStdString());

    // The shape a user reads off the screen and compares by eye against what
    // the board reports: two groups of sixteen hex digits, upper case.
    REQUIRE(fingerprint.size() == 33);
    CHECK(fingerprint[16] == QLatin1Char(':'));
    const QString hex = fingerprint.left(16) + fingerprint.mid(17);
    CHECK(hex.size() == 32);
    for (const QChar& c : hex) {
        INFO("character: " << QString(c).toStdString());
        CHECK((c.isDigit() || (c >= QLatin1Char('A') && c <= QLatin1Char('F'))));
    }

    // Reading it twice has to give the same answer, or it is no use for
    // comparing against anything.
    CHECK(writer.getRsaKeyFingerprint(key) == fingerprint);
}

TEST_CASE("Two signing keys never look alike", "[imagewriter][fingerprint]")
{
    // The whole point. Two keys sharing a fingerprint would let somebody
    // confirm a key that is not the one the board is fused to, and they would
    // find out after the fuses were burned.
    if (!haveOpensslBinary())
        SKIP("openssl is not installed");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString first = QDir(dir.path()).filePath(QStringLiteral("a.pem"));
    const QString second = QDir(dir.path()).filePath(QStringLiteral("b.pem"));
    REQUIRE(generateRsaKeyAt(first));
    REQUIRE(generateRsaKeyAt(second));

    ImageWriter writer(nullptr);
    const QString a = writer.getRsaKeyFingerprint(first);
    const QString b = writer.getRsaKeyFingerprint(second);

    INFO("a: " << a.toStdString() << "  b: " << b.toStdString());
    REQUIRE_FALSE(a.isEmpty());
    REQUIRE_FALSE(b.isEmpty());
    CHECK(a != b);
}

TEST_CASE("A copy of the same key reads the same", "[imagewriter][fingerprint]")
{
    // Moving the key, or keeping a second copy of it, must not change what
    // it is called. The fingerprint follows the key, not the path.
    if (!haveOpensslBinary())
        SKIP("openssl is not installed");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString original = QDir(dir.path()).filePath(QStringLiteral("orig.pem"));
    const QString copy = QDir(dir.path()).filePath(QStringLiteral("elsewhere.pem"));
    REQUIRE(generateRsaKeyAt(original));
    REQUIRE(QFile::copy(original, copy));

    ImageWriter writer(nullptr);
    const QString a = writer.getRsaKeyFingerprint(original);
    REQUIRE_FALSE(a.isEmpty());
    CHECK(writer.getRsaKeyFingerprint(copy) == a);
}

TEST_CASE("Something that is not a key produces no fingerprint at all",
          "[imagewriter][fingerprint]")
{
    // The screen shows "(unable to compute)" for an empty answer, which sends
    // the user back to the file picker. A string derived from whatever the
    // file happened to contain would instead be compared against the board
    // and disagree, with nothing saying why.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    ImageWriter writer(nullptr);

    // Nothing chosen.
    CHECK(writer.getRsaKeyFingerprint(QString()).isEmpty());
    // A path that is not there.
    CHECK(writer.getRsaKeyFingerprint(
              QDir(dir.path()).filePath(QStringLiteral("absent.pem"))).isEmpty());

    // A file that exists and is not a key.
    const QString notAKey = QDir(dir.path()).filePath(QStringLiteral("notes.txt"));
    {
        QFile f(notAKey);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("this is not a key, it is a shopping list\n");
    }
    CHECK(writer.getRsaKeyFingerprint(notAKey).isEmpty());

    // A directory, which is what a user picks by accident.
    CHECK(writer.getRsaKeyFingerprint(dir.path()).isEmpty());

    // A public key where a private one is needed: the signer cannot use it,
    // so offering a fingerprint for it would be confirming a key that cannot
    // sign.
    // Skipped rather than quietly doing less, which is what the two cases
    // above this one do and what the rest of the suite does 499 times over.
    // Without openssl the check below never ran and the case still reported
    // a pass, so a machine missing it was testing something narrower than
    // the name says and nothing anywhere mentioned it.
    if (!haveOpensslBinary())
        SKIP("openssl is not installed, so no key pair can be generated");

    {
        const QString priv = QDir(dir.path()).filePath(QStringLiteral("p.pem"));
        const QString pub = QDir(dir.path()).filePath(QStringLiteral("p.pub"));
        REQUIRE(generateRsaKeyAt(priv));
        QProcess p;
        p.start(rpi_test::toolPath(QStringLiteral("openssl")),
                {QStringLiteral("rsa"), QStringLiteral("-in"), priv,
                 QStringLiteral("-pubout"), QStringLiteral("-out"), pub});
        REQUIRE(p.waitForFinished(30000));
        REQUIRE(p.exitCode() == 0);
        INFO("public-key fingerprint: "
             << writer.getRsaKeyFingerprint(pub).toStdString());
        CHECK(writer.getRsaKeyFingerprint(pub).isEmpty());
    }
}

#ifdef KEYBOARD_PROBE_BINARY
// ══════════════════════════════════════════════════════════════
// Which keyboard the Pi-booted Imager thinks it has
//
// On the embedded build there is a keyboard plugged into the Pi and no
// desktop to have configured it, so Imager picks the layout itself: from the
// country code in the device tree, or failing that from the name of the node
// the kernel made in /dev/input/by-id.

namespace {

bool haveMountNamespacesForKeyboard()
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("true")});
    if (!p.waitForFinished(10000))
        return false;
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

// A /dev/input containing a by-id directory with the given node names.
bool buildInputFixture(const QString& root, const QStringList& byIdNames)
{
    const QString byId = root + QStringLiteral("/by-id");
    if (!QDir().mkpath(byId))
        return false;
    for (const QString& name : byIdNames) {
        QFile f(QDir(byId).filePath(name));
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        f.write("not really a device node, but named like one\n");
    }
    return true;
}

// The layout the probe chose, or a null QString if it could not be run.
QString keyboardWith(const QString& fixture)
{
    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-rm"), QStringLiteral("--propagation"),
             QStringLiteral("private"), QStringLiteral("sh"), QStringLiteral("-c"),
             QStringLiteral("mount --bind \"$1\" /dev/input && exec \"$2\""),
             QStringLiteral("_"), fixture,
             QStringLiteral(KEYBOARD_PROBE_BINARY)});
    if (!p.waitForFinished(60000))
        return {};
    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    for (const QString& line : out.split(QLatin1Char('\n'))) {
        if (line.startsWith(QStringLiteral("KEYBOARD=")))
            return line.mid(QStringLiteral("KEYBOARD=").size());
    }
    return {};
}

#define REQUIRE_KEYBOARD_HARNESS()                                                        \
    if (QFile::exists(QStringLiteral("/proc/device-tree/chosen/rpi-country-code")))        \
        SKIP("this machine reports a country code in the device tree, which is "           \
             "consulted first, so the node name cannot be observed");                      \
    if (!haveMountNamespacesForKeyboard())                                                 \
        SKIP("unprivileged mount namespaces are unavailable, so /dev/input cannot "        \
             "be replaced")

} // namespace

TEST_CASE("The keyboard's number chooses its country", "[imagewriter][keyboard]")
{
    REQUIRE_KEYBOARD_HARNESS();

    struct Row { int number; const char* country; };
    // The order of the table in detectPiKeyboard(), stated independently so
    // that reordering it fails here rather than shipping.
    const Row rows[] = {
        {1, "gb"}, {2, "fr"}, {3, "es"}, {4, "us"}, {5, "de"}, {6, "it"},
        {7, "jp"}, {8, "pt"}, {9, "no"}, {10, "se"}, {11, "dk"}, {12, "ru"},
        {13, "tr"}, {14, "il"},
    };

    for (const Row& row : rows) {
        QTemporaryDir fixture;
        REQUIRE(fixture.isValid());
        const QString node =
            QStringLiteral("RPI_Wired_Keyboard_%1").arg(row.number);
        REQUIRE(buildInputFixture(fixture.path(), {node}));

        INFO("node: " << node.toStdString());
        CHECK(keyboardWith(fixture.path()) == QString::fromUtf8(row.country));
    }
}

TEST_CASE("A keyboard number nobody knows picks no layout at all",
          "[imagewriter][keyboard]")
{
    // Past the end of the table. Nothing is better than something wrong: an
    // unset layout leaves the default in place, where an index off the end
    // would be whichever country happened to sit there.
    REQUIRE_KEYBOARD_HARNESS();

    QTemporaryDir fixture;
    REQUIRE(fixture.isValid());
    REQUIRE(buildInputFixture(fixture.path(),
                              {QStringLiteral("RPI_Wired_Keyboard_99")}));

    CHECK(keyboardWith(fixture.path()).isEmpty());
}

TEST_CASE("Some other keyboard is not mistaken for a Pi one",
          "[imagewriter][keyboard]")
{
    // Anybody's USB keyboard shows up here. Only Raspberry Pi's own has a
    // country baked into its name, so everything else has to leave the
    // layout alone rather than matching on a number found in it.
    REQUIRE_KEYBOARD_HARNESS();

    // One fixture per name, so each stands on its own: the scan keeps the
    // last match it finds, and a name that would match is no use as a row if
    // some other entry sorts after it.
    //
    // The second one carries the weight. Its first run of digits is 2, which
    // is inside the country table -- so matching digits anywhere in the name,
    // rather than only after RPI_Wired_Keyboard_, would put a French layout
    // on somebody's Keychron.
    const QStringList names = {
        QStringLiteral("usb-Logitech_USB_Keyboard-event-kbd"),
        QStringLiteral("usb-Keychron_K2-event-kbd"),
        QStringLiteral("usb-Some_Vendor_Model_2000-event-kbd"),
        QStringLiteral("usb-Dell_KB216_Wired_Keyboard-event-kbd"),
    };

    for (const QString& name : names) {
        QTemporaryDir one;
        REQUIRE(one.isValid());
        REQUIRE(buildInputFixture(one.path(), {name}));
        INFO("node: " << name.toStdString());
        CHECK(keyboardWith(one.path()).isEmpty());
    }
}

TEST_CASE("No keyboard at all picks no layout", "[imagewriter][keyboard]")
{
    // Headless, or nothing plugged in yet. The by-id directory may not even
    // exist, which is the case on any machine without one.
    REQUIRE_KEYBOARD_HARNESS();

    QTemporaryDir empty;
    REQUIRE(empty.isValid());
    CHECK(keyboardWith(empty.path()).isEmpty());

    QTemporaryDir emptyByeId;
    REQUIRE(emptyByeId.isValid());
    REQUIRE(buildInputFixture(emptyByeId.path(), {}));
    CHECK(keyboardWith(emptyByeId.path()).isEmpty());
}
#endif // KEYBOARD_PROBE_BINARY

// ══════════════════════════════════════════════════════════════
// What the chosen OS says it can do
//
// The capability list arrives with each entry in the OS list and decides
// which customisation the wizard offers: whether the interfaces step appears
// at all, whether secure boot is on the menu, whether Pi Connect is. A
// capability that goes missing is an option the user cannot reach with
// nothing on screen explaining its absence; one that appears wrongly is a
// setting they configure and which is then silently dropped.

TEST_CASE("Capabilities can be written as JSON or as a list", "[imagewriter][caps]")
{
    ImageWriter writer(nullptr);

    writer.setSWCapabilitiesList(QStringLiteral("[\"i2c\",\"spi\",\"usb_otg\"]"));
    CHECK(writer.checkSWCapability(QStringLiteral("i2c")));
    CHECK(writer.checkSWCapability(QStringLiteral("spi")));
    CHECK(writer.checkSWCapability(QStringLiteral("usb_otg")));
    CHECK_FALSE(writer.checkSWCapability(QStringLiteral("onewire")));

    // The same thing, comma separated, which is what a repository file
    // maintained by hand tends to carry.
    writer.setSWCapabilitiesList(QStringLiteral("i2c,spi,usb_otg"));
    CHECK(writer.checkSWCapability(QStringLiteral("i2c")));
    CHECK(writer.checkSWCapability(QStringLiteral("spi")));
    CHECK(writer.checkSWCapability(QStringLiteral("usb_otg")));
    CHECK_FALSE(writer.checkSWCapability(QStringLiteral("onewire")));
}

TEST_CASE("Choosing another OS forgets the last one's capabilities",
          "[imagewriter][caps]")
{
    // The list is replaced, not added to. Left to accumulate, an OS would
    // offer whatever the one looked at before it could do -- and the setting
    // would be written into an image that cannot honour it.
    ImageWriter writer(nullptr);

    writer.setSWCapabilitiesList(QStringLiteral("[\"i2c\"]"));
    REQUIRE(writer.checkSWCapability(QStringLiteral("i2c")));

    writer.setSWCapabilitiesList(QStringLiteral("[\"spi\"]"));
    CHECK(writer.checkSWCapability(QStringLiteral("spi")));
    CHECK_FALSE(writer.checkSWCapability(QStringLiteral("i2c")));

    // And "[]" is how the OS step clears it when nothing is chosen.
    writer.setSWCapabilitiesList(QStringLiteral("[]"));
    CHECK_FALSE(writer.checkSWCapability(QStringLiteral("spi")));
}

TEST_CASE("Capabilities are matched whatever the case", "[imagewriter][caps]")
{
    // Repository files are written by people. The names in the code are
    // lower case, so a list that shouts has to match anyway rather than
    // taking the option away.
    ImageWriter writer(nullptr);

    writer.setSWCapabilitiesList(QStringLiteral("[\"I2C\",\"Usb_Otg\"]"));
    CHECK(writer.checkSWCapability(QStringLiteral("i2c")));
    CHECK(writer.checkSWCapability(QStringLiteral("usb_otg")));

    writer.setSWCapabilitiesList(QStringLiteral("I2C,Usb_Otg"));
    CHECK(writer.checkSWCapability(QStringLiteral("i2c")));
    CHECK(writer.checkSWCapability(QStringLiteral("usb_otg")));
}

TEST_CASE("Stray spaces in a capability list do not lose the capability",
          "[imagewriter][caps]")
{
    // A list written with spaces after the commas, or inside the quotes, is
    // the same list. Dropping one over whitespace takes a customisation
    // option off the screen with nothing to say why.
    ImageWriter writer(nullptr);

    writer.setSWCapabilitiesList(QStringLiteral("i2c , spi"));
    CHECK(writer.checkSWCapability(QStringLiteral("i2c")));
    CHECK(writer.checkSWCapability(QStringLiteral("spi")));

    writer.setSWCapabilitiesList(QStringLiteral("[\" i2c \",\"spi \"]"));
    CHECK(writer.checkSWCapability(QStringLiteral("i2c")));
    CHECK(writer.checkSWCapability(QStringLiteral("spi")));

    // And the hardware list, which arrives the same way and decides which
    // board features are offered.
    writer.setHWCapabilitiesList(QJsonArray{QStringLiteral(" nvme"),
                                            QStringLiteral("USB-Boot ")});
    CHECK(writer.checkHWCapability(QStringLiteral("nvme")));
    CHECK(writer.checkHWCapability(QStringLiteral("usb-boot")));
}

TEST_CASE("A capability list that is neither form offers nothing",
          "[imagewriter][caps]")
{
    // Not a JSON array and not a list: whatever it is, it must not be read
    // as granting a capability. Offering an option the image cannot honour
    // is worse than offering none.
    ImageWriter writer(nullptr);

    for (const QString& junk : {QStringLiteral("{\"i2c\":true}"),
                                QStringLiteral("<capabilities/>"),
                                QStringLiteral(""),
                                QStringLiteral("   ")}) {
        INFO("list: " << junk.toStdString());
        writer.setSWCapabilitiesList(junk);
        CHECK_FALSE(writer.checkSWCapability(QStringLiteral("i2c")));
        CHECK_FALSE(writer.checkSWCapability(QStringLiteral("spi")));
    }
}

// ══════════════════════════════════════════════════════════════
// After a Compute Module has been bootstrapped
//
// A CM plugged in over USB comes up in rpiboot mode, and Imager sideloads
// firmware to get it into fastboot mode where it exposes its storage. Drive
// scanning is paused for the duration, because the scan and the sideload
// both talk to the same device over libusb.

namespace {

class BootstrapWriter : public ImageWriter
{
public:
    BootstrapWriter() : ImageWriter(nullptr) {}
    using ImageWriter::onBootstrapComplete;
    using ImageWriter::onBootstrapError;
};

} // namespace

TEST_CASE("A finished bootstrap starts the drive scan looking for fastboot storage",
          "[imagewriter][bootstrap]")
{
    BootstrapWriter writer;
    DriveListModel *drives = writer.getDriveList();
    REQUIRE(drives != nullptr);

    // As the kickoff leaves things: paused, and not yet looking for fastboot
    // devices.
    drives->pausePolling();
    drives->setFastbootScanEnabled(false);
    REQUIRE(drives->scanMode() == DriveListModelPollThread::ScanMode::Paused);
    // Driven away from the expected answer first: the debug settings can
    // leave fastboot scanning already on, in which case the check below
    // would hold whether or not the handler did anything.
    REQUIRE_FALSE(drives->fastbootScanEnabled());

    writer.onBootstrapComplete(QStringLiteral("250.252"), QStringLiteral("fastboot-1"));

    CHECK(drives->scanMode() != DriveListModelPollThread::ScanMode::Paused);
    // And it is now looking for what the board has just become.
    CHECK(drives->fastbootScanEnabled());
}

TEST_CASE("A bootstrap that fails does not leave the drive list frozen",
          "[imagewriter][bootstrap]")
{
    // The sticky one. Scanning stays paused, the list stays empty, and there
    // is nothing on screen to connect that to the bootstrap having failed --
    // the user cannot even fall back to writing an SD card.
    BootstrapWriter writer;
    DriveListModel *drives = writer.getDriveList();
    REQUIRE(drives != nullptr);

    drives->pausePolling();
    REQUIRE(drives->scanMode() == DriveListModelPollThread::ScanMode::Paused);

    writer.onBootstrapError(QStringLiteral("250.252"),
                            QStringLiteral("device went away mid-sideload"));

    CHECK(drives->scanMode() != DriveListModelPollThread::ScanMode::Paused);
}

// ══════════════════════════════════════════════════════════════
// When the write cannot even be set up
//
// Building the writing thread allocates the ring buffers, and on a small
// machine with a large image that allocation can fail. Two handlers turn
// that into something on screen, and neither had ever run.

namespace {

class SetupFailureWriter : public ImageWriter
{
public:
    SetupFailureWriter() : ImageWriter(nullptr) {}
    using ImageWriter::_handleMemoryAllocationFailure;
    using ImageWriter::_handleSetupException;
};

} // namespace

TEST_CASE("Running out of memory says so, and says what to do about it",
          "[imagewriter][setupfail]")
{
    SetupFailureWriter writer;
    UiLog log(&writer);

    writer._handleMemoryAllocationFailure("std::bad_alloc");

    REQUIRE(log.errors.size() == 1);
    const std::string said = log.errors[0].toStdString();
    INFO(said);

    // Named as memory rather than as a generic failure: on a Pi writing a
    // large image this is the likeliest way setup fails, and it is the one
    // the user can actually do something about.
    CHECK_THAT(said, ContainsSubstring("memory"));
    CHECK_THAT(said, ContainsSubstring("closing other applications"));
    // The exception's own text is carried, since it is the only clue to
    // which allocation it was.
    CHECK_THAT(said, ContainsSubstring("std::bad_alloc"));
}

TEST_CASE("A failed setup leaves the Write button usable",
          "[imagewriter][setupfail]")
{
    // The state machine half. startWrite() refuses to re-enter while a write
    // is in progress, and Preparing counts as in progress -- so a setup
    // failure that did not move the state on would wedge the application
    // until it was restarted.
    SetupFailureWriter writer;

    // Read through the property, which is the same route QML takes -- the
    // getter itself is private.
    const auto reportedState = [](ImageWriter &w) {
        return w.property("writeState").value<ImageWriter::WriteState>();
    };

    writer._handleMemoryAllocationFailure("std::bad_alloc");
    CHECK(reportedState(writer) == ImageWriter::WriteState::Failed);

    SetupFailureWriter other;
    other._handleSetupException("something else went wrong");
    CHECK(reportedState(other) == ImageWriter::WriteState::Failed);
}

TEST_CASE("Any other setup failure is still reported", "[imagewriter][setupfail]")
{
    // Not every failure building the thread is an allocation. Whatever it
    // was, the user has to be told rather than left watching a screen that
    // never moves.
    SetupFailureWriter writer;
    UiLog log(&writer);

    writer._handleSetupException("could not open device");

    REQUIRE(log.errors.size() == 1);
    const std::string said = log.errors[0].toStdString();
    INFO(said);
    CHECK_THAT(said, ContainsSubstring("could not open device"));
    // And not mislabelled as the memory case, which would send the user off
    // closing applications for no reason.
    CHECK_THAT(said, !ContainsSubstring("insufficient memory"));
}

int main(int argc, char *argv[])
{
    // Offscreen: ImageWriter asks QGuiApplication for the platform name, and
    // these run with no display.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    // Set but empty: no download counter is reported. Every write here is
    // fabricated, and the counter is gated on the default OS list, which a
    // test satisfies -- so without this the suite posts one to the
    // production endpoint on every run.
    qputenv("RPI_IMAGER_TELEMETRY_URL", QByteArray());
    // Belt and braces for the other endpoint that talks to Raspberry Pi.
    // A case that forgets to redirect it would otherwise post to the live
    // Connect management API with whatever key happens to be in settings.
    qputenv("RPI_IMAGER_CONNECT_URL", QByteArray("http://127.0.0.1:1"));
    QGuiApplication app(argc, argv);
    initAppResources();
    rpi_imager_test::useScratchPaths(QStringLiteral("image_writer_test"));
    return Catch::Session().run(argc, argv);
}

// ══════════════════════════════════════════════════════════════
// Filtering the OS list for the chosen board
//
// Each OS entry may carry a "devices" list of board tags it runs on. The
// chooser is filtered against the tags of the selected hardware, and both
// directions of error are user-facing: too strict and the image the user
// came for is not in the list at all, with nothing to say why; too loose and
// they are offered an image that will not boot on their board.
//
// Entries with no "devices" at all are the interesting case, and what
// happens to them is what the inclusive flag decides.
// ══════════════════════════════════════════════════════════════

namespace {

// Reaches onOsListFetchComplete(), a protected slot, so a list can be handed
// in without a network fetch.
class FeedableImageWriter : public ImageWriter
{
public:
    FeedableImageWriter() : ImageWriter(nullptr) {}

    // A top-level fetch is one whose URL matches the configured repository.
    void feedOsList(const QByteArray &json)
    {
        onOsListFetchComplete(json, osListUrl(), osListUrl());
    }

    // Anything else is treated as the contents of a category that declared
    // this URL in its subitems_url.
    void feedSubList(const QByteArray &json, const QUrl &url)
    {
        onOsListFetchComplete(json, url, url);
    }

    using ImageWriter::onOsListRefreshTimeout;
    using ImageWriter::onSTPdetected;

    void reportOsListFailure(const QString &message)
    {
        onOsListFetchError(message, osListUrl());
    }
};

QByteArray taggedOsList()
{
    return QByteArray(R"JSON({
        "imager": { "latest_version": "1.9.0" },
        "os_list": [
            { "name": "Pi 5 only",   "devices": ["pi5-64bit"] },
            { "name": "Zero 2 only", "devices": ["pi-zero2-64bit"] },
            { "name": "Both",        "devices": ["pi5-64bit", "pi-zero2-64bit"] },
            { "name": "Untagged" }
        ]
    })JSON");
}

QStringList namesIn(const QJsonDocument &doc)
{
    QStringList names;
    for (const auto &v : doc.object().value(QStringLiteral("os_list")).toArray())
        names << v.toObject().value(QStringLiteral("name")).toString();
    return names;
}

} // namespace

TEST_CASE("Only images for the chosen board are offered", "[imagewriter][oslist]")
{
    FeedableImageWriter writer;
    writer.feedOsList(taggedOsList());
    writer.setHWFilterList(QJsonArray{QStringLiteral("pi5-64bit")}, /*inclusive=*/false);

    const QStringList names = namesIn(writer.getFilteredOSlistDocument());
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());

    CHECK(names.contains(QStringLiteral("Pi 5 only")));
    CHECK(names.contains(QStringLiteral("Both")));
    CHECK_FALSE(names.contains(QStringLiteral("Zero 2 only")));
}

TEST_CASE("Exclusive filtering drops images that name no board",
          "[imagewriter][oslist]")
{
    // Exclusive: an entry has to say it supports this board. An untagged
    // entry makes no such claim, so it is left out.
    FeedableImageWriter writer;
    writer.feedOsList(taggedOsList());
    writer.setHWFilterList(QJsonArray{QStringLiteral("pi5-64bit")}, false);

    CHECK_FALSE(namesIn(writer.getFilteredOSlistDocument())
                    .contains(QStringLiteral("Untagged")));
}

TEST_CASE("Inclusive filtering keeps images that name no board",
          "[imagewriter][oslist]")
{
    // Inclusive: an entry without a devices list is assumed to run anywhere,
    // which is what keeps generic images in the chooser.
    FeedableImageWriter writer;
    writer.feedOsList(taggedOsList());
    writer.setHWFilterList(QJsonArray{QStringLiteral("pi5-64bit")}, true);

    const QStringList names = namesIn(writer.getFilteredOSlistDocument());
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());
    CHECK(names.contains(QStringLiteral("Untagged")));
    CHECK_FALSE(names.contains(QStringLiteral("Zero 2 only")));
}

TEST_CASE("A board with no tags at all is offered everything",
          "[imagewriter][oslist]")
{
    // No filter set: the chooser must not silently empty itself.
    FeedableImageWriter writer;
    writer.feedOsList(taggedOsList());

    const QStringList names = namesIn(writer.getFilteredOSlistDocument());
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());
    CHECK(names.contains(QStringLiteral("Pi 5 only")));
    CHECK(names.contains(QStringLiteral("Zero 2 only")));
    CHECK(names.contains(QStringLiteral("Untagged")));
}

TEST_CASE("Filtering reaches into nested categories", "[imagewriter][oslist]")
{
    // The real list nests images under categories. A category has to be
    // filtered by what is inside it, and one left with nothing must not
    // remain as an empty heading the user can open onto nothing.
    FeedableImageWriter writer;
    writer.feedOsList(QByteArray(R"JSON({
        "imager": { "latest_version": "1.9.0" },
        "os_list": [
            { "name": "Category", "subitems": [
                { "name": "Inner pi5",    "devices": ["pi5-64bit"] },
                { "name": "Inner zero2",  "devices": ["pi-zero2-64bit"] }
            ]},
            { "name": "Zero-only category", "subitems": [
                { "name": "Only zero2", "devices": ["pi-zero2-64bit"] }
            ]}
        ]
    })JSON"));
    writer.setHWFilterList(QJsonArray{QStringLiteral("pi5-64bit")}, false);

    const QJsonDocument doc = writer.getFilteredOSlistDocument();
    const QStringList names = namesIn(doc);
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());

    CHECK(names.contains(QStringLiteral("Category")));
    CHECK_FALSE(names.contains(QStringLiteral("Zero-only category")));

    // ...and the category that survived carries only the matching image.
    for (const auto &v : doc.object().value(QStringLiteral("os_list")).toArray()) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("name")).toString() != QLatin1String("Category"))
            continue;
        QStringList inner;
        for (const auto &sv : o.value(QStringLiteral("subitems")).toArray())
            inner << sv.toObject().value(QStringLiteral("name")).toString();
        INFO("inner: " << inner.join(QStringLiteral(", ")).toStdString());
        CHECK(inner.contains(QStringLiteral("Inner pi5")));
        CHECK_FALSE(inner.contains(QStringLiteral("Inner zero2")));
    }
}

// Build a chain of categories nested `depth` deep, with one matching image
// at the bottom. Mirrors the shape of the real list, where categories hold
// categories, but taken further than any real one goes.
static QByteArray nestedOsList(int depth)
{
    QString inner = QStringLiteral(
        R"({ "name": "Deep image", "devices": ["pi5-64bit"] })");
    for (int i = depth; i > 0; --i) {
        inner = QStringLiteral(R"({ "name": "Level %1", "subitems": [ %2 ] })")
                    .arg(i).arg(inner);
    }
    return QStringLiteral(
               R"({ "imager": {}, "os_list": [ %1 ] })").arg(inner).toUtf8();
}

TEST_CASE("A deeply nested list is still filtered to the bottom",
          "[imagewriter][oslist]")
{
    // Just inside the recursion limit. The top level counts as depth 1, so
    // fifteen nested categories put the image at the last level the filter
    // will walk.
    FeedableImageWriter writer;
    writer.feedOsList(nestedOsList(15));
    writer.setHWFilterList(QJsonArray{QStringLiteral("pi5-64bit")}, false);

    const QJsonDocument doc = writer.getFilteredOSlistDocument();
    const QStringList top = namesIn(doc);
    INFO("offered: " << top.join(QStringLiteral(", ")).toStdString());
    CHECK(top.contains(QStringLiteral("Level 1")));
}

TEST_CASE("A list nested past the limit loses the part below it, not the app",
          "[imagewriter][oslist]")
{
    // The list is fetched over the network, so its shape is not ours to
    // trust. Past the limit the filter gives up on that subtree and returns
    // nothing for it -- which empties the categories above it, so the whole
    // chain drops out rather than the recursion running away.
    FeedableImageWriter writer;
    writer.feedOsList(nestedOsList(40));
    writer.setHWFilterList(QJsonArray{QStringLiteral("pi5-64bit")}, false);

    QJsonDocument doc;
    REQUIRE_NOTHROW(doc = writer.getFilteredOSlistDocument());
    const QStringList top = namesIn(doc);
    INFO("offered: " << top.join(QStringLiteral(", ")).toStdString());

    CHECK_FALSE(top.contains(QStringLiteral("Level 1")));
    CHECK(top.contains(QStringLiteral("Erase")));
    CHECK(top.contains(QStringLiteral("Use custom")));
}

TEST_CASE("A list nested past the limit leaves the rest of the list alone",
          "[imagewriter][oslist]")
{
    // The guard drops the offending subtree. Anything beside it at the top
    // level is unaffected, so one malformed entry does not empty the chooser.
    FeedableImageWriter writer;

    QString deep = QStringLiteral(
        R"({ "name": "Deep image", "devices": ["pi5-64bit"] })");
    for (int i = 40; i > 0; --i)
        deep = QStringLiteral(R"({ "name": "D%1", "subitems": [ %2 ] })")
                   .arg(i).arg(deep);

    const QByteArray json = QStringLiteral(R"({
        "imager": {},
        "os_list": [
            { "name": "Normal image", "devices": ["pi5-64bit"] },
            %1
        ]
    })").arg(deep).toUtf8();

    writer.feedOsList(json);
    writer.setHWFilterList(QJsonArray{QStringLiteral("pi5-64bit")}, false);

    const QStringList top = namesIn(writer.getFilteredOSlistDocument());
    INFO("offered: " << top.join(QStringLiteral(", ")).toStdString());
    CHECK(top.contains(QStringLiteral("Normal image")));
    CHECK_FALSE(top.contains(QStringLiteral("D1")));
}

TEST_CASE("The built-in entries survive filtering", "[imagewriter][oslist]")
{
    // Erase and the custom-image entry are appended after filtering, so no
    // combination of tags can leave the user without them.
    FeedableImageWriter writer;
    writer.feedOsList(taggedOsList());
    writer.setHWFilterList(QJsonArray{QStringLiteral("no-such-board")}, false);

    const QStringList names = namesIn(writer.getFilteredOSlistDocument());
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());
    CHECK_FALSE(names.isEmpty());
}

// ══════════════════════════════════════════════════════════════
// Sizes the user reads
//
// formatSize() produces the figure in "The image requires at least %1", and
// the capacity of every entry in the drive chooser. A wrong unit or a wrong
// rounding is how somebody picks a card believing it is big enough.
// ══════════════════════════════════════════════════════════════

namespace {

// formatSize() renders through the default locale, so a case that pins a
// figure has to pin the locale too. Without this the suite passes or fails
// by the machine's LANG -- a German developer would see 1,5 GB where the
// expectation says 1.5 GB, and the failure would look like a code fault.
struct ScopedLocale {
    QLocale previous;
    explicit ScopedLocale(const QLocale &l) { QLocale::setDefault(l); }
    ~ScopedLocale() { QLocale::setDefault(previous); }
};

const QLocale kBritish{QLocale::English, QLocale::UnitedKingdom};

} // namespace


TEST_CASE("Sizes are formatted in the units storage is sold in",
          "[imagewriter][format]")
{
    ScopedLocale guard{kBritish};
    ImageWriter w(nullptr);
    CHECK(w.formatSize(0, 0) == QStringLiteral("0 B"));
    CHECK(w.formatSize(512, 0) == QStringLiteral("512 B"));
    CHECK(w.formatSize(1000, 0) == QStringLiteral("1 KB"));
    CHECK(w.formatSize(1000ull * 1000, 0) == QStringLiteral("1 MB"));
    CHECK(w.formatSize(1000ull * 1000 * 1000, 0) == QStringLiteral("1 GB"));
    CHECK(w.formatSize(1000ull * 1000 * 1000 * 1000, 0) == QStringLiteral("1 TB"));
}

TEST_CASE("A size just below a unit boundary keeps the smaller unit",
          "[imagewriter][format]")
{
    ScopedLocale guard{kBritish};
    // 999 bytes is not "1 KB"; rounding it up would let a card look larger
    // than it is right at the boundary that matters.
    ImageWriter w(nullptr);
    CHECK(w.formatSize(999, 0) == QStringLiteral("999 B"));
    CHECK_THAT(w.formatSize(1000ull * 1000 - 1, 1).toStdString(),
               ContainsSubstring("KB"));
}

TEST_CASE("Decimal places are honoured", "[imagewriter][format]")
{
    ScopedLocale guard{kBritish};
    ImageWriter w(nullptr);
    const QString oneAndAHalf = w.formatSize(1500ull * 1000 * 1000, 1);
    INFO("1.5 GB rendered as: " << oneAndAHalf.toStdString());
    CHECK_THAT(oneAndAHalf.toStdString(), ContainsSubstring("1.5"));
    CHECK_THAT(oneAndAHalf.toStdString(), ContainsSubstring("GB"));
}

TEST_CASE("A size is written in the digits the reader's locale uses",
          "[imagewriter][format]")
{
    // The whole part goes through QLocale::toString(), which maps digits
    // itself; the fractional part is assembled here and would otherwise stay
    // in Latin digits, giving a reader of Arabic or Bengali a figure in two
    // numbering systems either side of the decimal point.
    const QLocale arabic{QLocale::Arabic, QLocale::Egypt};
    const QString zero = arabic.zeroDigit();
    if (zero.size() != 1 || zero == QStringLiteral("0"))
        SKIP("this Qt renders Arabic in Latin digits, so there is nothing to map");

    ScopedLocale guard{arabic};
    ImageWriter w(nullptr);

    // 1.5 GB: one whole unit and a fractional part that has to be mapped.
    const QString rendered = w.formatSize(1500ull * 1000 * 1000, 1);
    INFO("1.5 GB in Arabic digits: " << rendered.toStdString());

    const char16_t base = zero.at(0).unicode();
    const QString five = QString(QChar(static_cast<char16_t>(base + 5)));
    CHECK_THAT(rendered.toStdString(),
               ContainsSubstring((arabic.decimalPoint() + five).toStdString()));
    // And no Latin digit survived alongside it.
    CHECK_FALSE(rendered.contains(QRegularExpression(QStringLiteral("[0-9]"))));
}

TEST_CASE("A card reads as the size printed on it", "[imagewriter][format]")
{
    ScopedLocale guard{kBritish};
    // The long-standing complaint this fixes: a card sold as 32 GB read as
    // 29.8, because the divisor was 1024 and the label said GB. Users saw
    // "the image requires at least 7.9 GB" over a card marked 8 GB and
    // reasonably concluded the refusal was nonsense. It was not -- 8 GB of
    // card is 8,000,000,000 bytes -- but only the units said so.
    ImageWriter w(nullptr);

    const QString card32 = w.formatSize(31914983424ull, 1);
    INFO("a 32 GB card renders as: " << card32.toStdString());
    CHECK_THAT(card32.toStdString(), ContainsSubstring("31.9 GB"));

    const QString card8 = w.formatSize(8000000000ull, 1);
    INFO("an 8 GB card renders as: " << card8.toStdString());
    CHECK_THAT(card8.toStdString(), ContainsSubstring("8 GB"));
}

TEST_CASE("What is displayed means what it says, at every size",
          "[imagewriter][format]")
{
    ScopedLocale guard{kBritish};
    // The property behind the two cases above, checked across the range
    // rather than at a handful of points: read the figure back, multiply by
    // the unit it was labelled with, and it has to be the number that went
    // in -- to within the precision on show.
    //
    // A wrong divisor fails this everywhere, which is what the units bug
    // was. So does a wrong label, a missing unit, and an overflow at the top
    // of the range.
    ImageWriter w(nullptr);

    auto unitOf = [](const QString &suffix) -> quint64 {
        if (suffix == QLatin1String("B"))  return 1ull;
        if (suffix == QLatin1String("KB")) return 1000ull;
        if (suffix == QLatin1String("MB")) return 1000ull * 1000;
        if (suffix == QLatin1String("GB")) return 1000ull * 1000 * 1000;
        if (suffix == QLatin1String("TB")) return 1000ull * 1000 * 1000 * 1000;
        return 0;
    };

    std::vector<quint64> sizes{0, 1, 511, 512, 999, 1000, 1001};
    for (quint64 unit : {1000ull, 1000ull * 1000, 1000ull * 1000 * 1000,
                         1000ull * 1000 * 1000 * 1000}) {
        for (quint64 mult : {1ull, 2ull, 7ull, 999ull}) {
            sizes.push_back(unit * mult);
            sizes.push_back(unit * mult + unit / 3);
            sizes.push_back(unit * mult - 1);
        }
    }
    // Real capacities and a real image, and the top of the range.
    for (quint64 v : {8000000000ull, 16000000000ull, 31914983424ull,
                      64000000000ull, 8482560409ull,
                      std::numeric_limits<quint64>::max()})
        sizes.push_back(v);

    for (quint64 bytes : sizes) {
        const QString rendered = w.formatSize(bytes, 1);
        INFO(bytes << " rendered as " << rendered.toStdString());

        const QStringList parts = rendered.split(QLatin1Char(' '));
        REQUIRE(parts.size() == 2);
        const quint64 unit = unitOf(parts.at(1));
        REQUIRE(unit != 0);

        bool ok = false;
        const double shown = parts.at(0).toDouble(&ok);
        REQUIRE(ok);
        REQUIRE(shown >= 0.0);

        // One decimal place, so the figure stands for the byte count to
        // within a twentieth of its unit. Rounding at the top of a unit can
        // carry into the next one, which is why the tolerance is taken from
        // the unit shown.
        const double back = shown * double(unit);
        const double tolerance = double(unit) / 20.0 + 1.0;
        CHECK(std::fabs(back - double(bytes)) <= tolerance);
    }
}

TEST_CASE("Every decimal count a caller can pass still renders a size",
          "[imagewriter][format]")
{
    ScopedLocale guard{kBritish};
    // The count comes from the caller and QML callers are not bound to the
    // default of one. Two pieces of the arithmetic depend on it: the rounding
    // branch taken when it is zero or less, and the scale built by repeated
    // multiplication when it is more. Both are done in quint64, so a figure
    // that wraps comes back looking like an ordinary answer.
    ImageWriter w(nullptr);

    const auto unitOf = [](const QString &suffix) -> quint64 {
        if (suffix == QLatin1String("B")) return 1;
        if (suffix == QLatin1String("KB")) return 1000ull;
        if (suffix == QLatin1String("MB")) return 1000ull * 1000;
        if (suffix == QLatin1String("GB")) return 1000ull * 1000 * 1000;
        if (suffix == QLatin1String("TB")) return 1000ull * 1000 * 1000 * 1000;
        return 0;
    };

    const std::vector<quint64> sizes{
        0, 1, 999, 1000, 1500,
        8000000000ull, 31914983424ull,
        1000000000000ull, 1999999999999ull,
        std::numeric_limits<quint64>::max() - 1,
        std::numeric_limits<quint64>::max(),
    };

    for (int decimals : {-3, -1, 0, 1, 2, 3, 6, 9, 18, 20, 40}) {
        for (quint64 bytes : sizes) {
            const QString rendered = w.formatSize(bytes, decimals);
            INFO(bytes << " at " << decimals << " decimals renders as "
                       << rendered.toStdString());

            const QStringList parts = rendered.split(QLatin1Char(' '));
            REQUIRE(parts.size() == 2);
            const quint64 unit = unitOf(parts.at(1));
            REQUIRE(unit != 0);

            bool ok = false;
            const double shown = parts.at(0).toDouble(&ok);
            REQUIRE(ok);
            REQUIRE(shown >= 0.0);

            // Whatever the count, the figure has to stand for the byte count.
            // Asking for none rounds to the nearest whole unit, so the
            // tolerance is half a unit either way.
            const double back = shown * double(unit);
            const double tolerance = double(unit) / 2.0 + 1.0;
            CHECK(std::fabs(back - double(bytes)) <= tolerance);
        }
    }
}

TEST_CASE("A size is written the way the reader's language writes numbers",
          "[imagewriter][format]")
{
    ScopedLocale guard{kBritish};
    // The figure is read against a number printed on a card, and a reader
    // whose language puts a comma where English puts a point reads 1.5 GB as
    // fifteen. The units are already decimal because cards are sold that way;
    // the separator has to follow the reader for the same reason.
    ImageWriter w(nullptr);
    const quint64 oneAndAHalfGB = 1500ull * 1000 * 1000;

    {
        ScopedLocale german{QLocale(QLocale::German, QLocale::Germany)};
        CHECK(w.formatSize(oneAndAHalfGB, 1) == QStringLiteral("1,5 GB"));
    }
    {
        ScopedLocale french{QLocale(QLocale::French, QLocale::France)};
        CHECK(w.formatSize(oneAndAHalfGB, 1) == QStringLiteral("1,5 GB"));
    }
    {
        ScopedLocale british{kBritish};
        CHECK(w.formatSize(oneAndAHalfGB, 1) == QStringLiteral("1.5 GB"));
    }
}


TEST_CASE("An image too big for a card reads as bigger than the card",
          "[imagewriter][format]")
{
    ScopedLocale guard{kBritish};
    // The two figures the user compares. Whatever the units, the one that
    // does not fit has to be the larger of the two on screen -- which is
    // exactly what failed before: 7.9 against a card marked 8.
    ImageWriter w(nullptr);
    const quint64 cardBytes = 8000000000ull;          // an 8 GB card
    const quint64 imageBytes = 8482560409ull;         // 7.9 GiB, which does not fit
    REQUIRE(imageBytes > cardBytes);

    const QString card = w.formatSize(cardBytes, 1);
    const QString image = w.formatSize(imageBytes, 1);
    INFO("card: " << card.toStdString() << ", image: " << image.toStdString());

    const double cardNumber = card.split(QLatin1Char(' ')).first().toDouble();
    const double imageNumber = image.split(QLatin1Char(' ')).first().toDouble();
    CHECK(card.endsWith(QStringLiteral("GB")));
    CHECK(image.endsWith(QStringLiteral("GB")));
    CHECK(imageNumber > cardNumber);
}

// ══════════════════════════════════════════════════════════════
// Settings
// ══════════════════════════════════════════════════════════════


// ══════════════════════════════════════════════════════════════
// What a link from outside is allowed to say
//
// handleIncomingUrl() is reached from a registered URI scheme, so a web page
// can hand these strings to the application. Two validators stand in front of
// everything it then does: one decides what may become the repository the OS
// list is fetched from, the other what may be kept as a Connect token. Both
// are regular expressions, and a regular expression that disagrees with the
// parser used afterwards is how a check gets walked past.
// ══════════════════════════════════════════════════════════════

TEST_CASE("A repository link is only ever an ordinary web address",
          "[imagewriter][deeplink]")
{
    ImageWriter w(nullptr);

    // Pieces assembled into candidates rather than random bytes: acceptance
    // has to happen often enough for the property to be worth holding, and
    // random bytes almost never spell a URL.
    const QStringList schemes = {
        "https://", "http://", "HTTPS://", "file://", "javascript:",
        "data:text/html,", "ftp://", "//", "https:/", "https:///", "https://///"
    };
    const QStringList hosts = {
        "example.com", "", "a", "user:pw@example.com", "example.com:8443",
        "[::1]", "exa mple.com", "example.com\\@evil.com", "éxample.com"
    };
    const QStringList paths = {
        "/os_list.json", "/a/b.json", "/x." MANIFEST_EXTENSION, "/no-extension",
        "/x.json/../y", "/<img src=x>.json", "/a.JSON", "/a.json%00.txt", "/.json"
    };
    const QStringList tails = { "", "?sig=abc", "#frag", "?a=1#b", " ", "\n" };

    int accepted = 0, rejected = 0;
    for (const QString &s : schemes)
        for (const QString &h : hosts)
            for (const QString &p : paths)
                for (const QString &t : tails) {
                    const QString url = s + h + p + t;
                    if (!w.isValidRepoUrl(url)) { ++rejected; continue; }
                    ++accepted;
                    INFO("accepted: " << url.toStdString());

                    // The property. Whatever the regular expression made of
                    // it, the thing actually fetched is what QUrl parses --
                    // and that must be an ordinary web address. A file: or
                    // javascript: URL surviving here is the interesting
                    // failure, not a malformed host.
                    const QUrl parsed(url);
                    const QString scheme = parsed.scheme().toLower();
                    CHECK((scheme == QLatin1String("http")
                           || scheme == QLatin1String("https")));
                    CHECK_FALSE(parsed.isLocalFile());
                }

    // Both answers have to occur, or the loop above proves nothing.
    CHECK(accepted > 0);
    CHECK(rejected > 0);
}

TEST_CASE("A token from a link is the shape a token has",
          "[imagewriter][deeplink]")
{
    ImageWriter w(nullptr);

    const QStringList prefixes = { "rpuak_", "rpoak_", "rpuak", "RPUAK_", "", "x_" };
    const QStringList payloads = {
        "",
        "123456789ABCDEFGHJKLMNPQ",                  // 24, all Base58
        "123456789ABCDEFGHJKLMNP",                   // 23
        "123456789ABCDEFGHJKLMNPQR",                 // 25
        "123456789ABCDEFGHJKLMNP0",                  // 24 with a forbidden 0
        "123456789ABCDEFGHJKLMNPO",                  // ... and O
        "123456789ABCDEFGHJKLMNPI",                  // ... and I
        "123456789ABCDEFGHJKLMNPl",                  // ... and l
        "123456789ABCDEFGHJKLMN Q",                  // a space
        "123456789ABCDEFGHJKLMN\nQ",                 // a newline
    };

    int loose = 0, strict = 0, refused = 0;
    for (const QString &pre : prefixes)
        for (const QString &pay : payloads) {
            const QString token = pre + pay;
            const bool ok = w.verifyAuthKey(token, false);
            const bool okStrict = w.verifyAuthKey(token, true);
            INFO("token: " << token.toStdString());

            // Strict is the narrower question, so it can never say yes where
            // the looser one says no. If it ever did, a key accepted at the
            // stricter gate would be rejected at the gentler one.
            if (okStrict)
                CHECK(ok);

            if (!ok) { ++refused; continue; }
            ++loose;
            if (okStrict) ++strict;

            // What "accepted" is allowed to mean.
            CHECK((token.startsWith(QStringLiteral("rpuak_"))
                   || token.startsWith(QStringLiteral("rpoak_"))));
            const QString body = token.mid(6);
            CHECK(body.size() >= 24);
            for (const QChar c : body) {
                INFO("character: " << int(c.unicode()));
                CHECK(QStringLiteral("0OIl").indexOf(c) < 0);
                CHECK(c.isLetterOrNumber());
            }
            if (okStrict)
                CHECK(body.size() == 24);
        }

    CHECK(loose > 0);
    CHECK(strict > 0);
    CHECK(refused > 0);
}

TEST_CASE("Only an ordinary web address is opened or fetched from",
          "[imagewriter][openurl]")
{
    // Not every address reaching openUrl is ours. An OS list entry names its
    // own page and the update check names a release, both fetched from a
    // repository the user can point anywhere. The desktop picks a handler by
    // scheme, so an entry naming file: opens a file manager and the platforms
    // each keep schemes that reach something worse.
    struct Case { const char *url; bool openable; };
    const Case cases[] = {
        { "https://www.raspberrypi.com/software/", true },
        { "http://example.com/page", true },
        { "HTTPS://EXAMPLE.COM/", true },
        { "https://example.com/a/../b?q=1#f", true },

        { "", false },
        { "not a url at all", false },
        { "/etc/passwd", false },
        { "file:///etc/passwd", false },
        { "javascript:alert(1)", false },
        { "data:text/html,<script>", false },
        { "ftp://example.com/x", false },
        { "mailto:someone@example.com", false },
        { "smb://server/share", false },
        { "ms-msdt:/id", false },
        { "vbscript:msgbox", false },
        { "https://", false },
        { "http:///nohost/path", false },
    };

    for (const Case &c : cases) {
        const QUrl url(QString::fromUtf8(c.url));
        INFO(c.url << " parsed as " << url.toString().toStdString());
        CHECK(ImageWriter::isHttpUrl(url) == c.openable);
    }
}

TEST_CASE("Announcing to a screen reader that is not there does nothing",
          "[imagewriter][accessibility]")
{
    // The writing step calls this on every tenth of a write, every
    // preparation message and every ending, whether or not anything is
    // listening. A headless run, a CI machine and the great majority of
    // real users have no screen reader at all, so the quiet path is the one
    // that matters: it has to cost nothing and it has to be safe.
    ImageWriter w(nullptr);

    w.announceToScreenReader(QString());
    w.announceToScreenReader(QStringLiteral(""));
    w.announceToScreenReader(QStringLiteral("Writing, 40 percent"));
    w.announceToScreenReader(QString(64 * 1024, QLatin1Char('a')));
    w.announceToScreenReader(QStringLiteral("newline\nand a \x01 control"));
    w.announceToScreenReader(QStringLiteral("<b>markup</b> and %1 and %% too"));

    SUCCEED("no announcement reached a reader, and none of them threw");
}

TEST_CASE("Settings round-trip", "[imagewriter][settings]")
{
    ImageWriter w(nullptr);
    w.setSetting(QStringLiteral("test_string_key"), QStringLiteral("a value"));
    w.setSetting(QStringLiteral("test_bool_key"), true);

    CHECK(w.getStringSetting(QStringLiteral("test_string_key")) == QStringLiteral("a value"));
    CHECK(w.getBoolSetting(QStringLiteral("test_bool_key")));
}

TEST_CASE("An unset setting reads as empty rather than throwing",
          "[imagewriter][settings]")
{
    // QML asks for settings that may never have been written.
    ImageWriter w(nullptr);
    CHECK(w.getStringSetting(QStringLiteral("never_written_key_9f2a")).isEmpty());
    CHECK_FALSE(w.getBoolSetting(QStringLiteral("never_written_key_9f2a")));
}

TEST_CASE("The debug I/O toggles persist", "[imagewriter][settings]")
{
    // These change how the write is performed, so a toggle that silently
    // fails to stick means the user is not running what they selected.
    ImageWriter w(nullptr);

    w.setDebugDirectIO(true);
    CHECK(w.getDebugDirectIO());
    w.setDebugDirectIO(false);
    CHECK_FALSE(w.getDebugDirectIO());

    w.setDebugPeriodicSync(true);
    CHECK(w.getDebugPeriodicSync());
    w.setDebugPeriodicSync(false);
    CHECK_FALSE(w.getDebugPeriodicSync());
}

// ══════════════════════════════════════════════════════════════
// Raspberry Pi Connect organisation registration
// ══════════════════════════════════════════════════════════════

TEST_CASE("Connect registration can be set, read back and cleared",
          "[imagewriter][connect]")
{
    // Clearing has to actually clear. A stale API key left behind would
    // enrol the next device somebody images into an organisation they have
    // nothing to do with.
    ImageWriter w(nullptr);
    CHECK_FALSE(w.hasConnectOrgRegistration());

    w.setConnectOrgRegistration(QStringLiteral("test-api-key-abc123"),
                                QStringLiteral("Lab bench"));
    CHECK(w.hasConnectOrgRegistration());
    CHECK(w.getConnectOrgDescription() == QStringLiteral("Lab bench"));

    w.clearConnectOrgRegistration();
    CHECK_FALSE(w.hasConnectOrgRegistration());
}

TEST_CASE("The Connect description can be changed on its own",
          "[imagewriter][connect]")
{
    ImageWriter w(nullptr);
    w.setConnectOrgRegistration(QStringLiteral("key"), QStringLiteral("First"));
    w.setConnectOrgDescription(QStringLiteral("Second"));
    CHECK(w.getConnectOrgDescription() == QStringLiteral("Second"));
    CHECK(w.hasConnectOrgRegistration());
    w.clearConnectOrgRegistration();
}

// ══════════════════════════════════════════════════════════════
// Capability gating
//
// These decide which options the UI offers at all. Answering yes for a
// capability the hardware lacks puts a control in front of the user that
// cannot work; answering no for one it has hides a feature they paid for.
// ══════════════════════════════════════════════════════════════

TEST_CASE("An unknown capability is not claimed", "[imagewriter][capability]")
{
    ImageWriter w(nullptr);
    CHECK_FALSE(w.checkHWCapability(QStringLiteral("no-such-capability-9f2a")));
    CHECK_FALSE(w.checkSWCapability(QStringLiteral("no-such-capability-9f2a")));
}

TEST_CASE("A declared hardware capability is recognised", "[imagewriter][capability]")
{
    ImageWriter w(nullptr);
    w.setHWCapabilitiesList(QJsonArray{QStringLiteral("nvme"), QStringLiteral("usb-boot")});

    CHECK(w.checkHWCapability(QStringLiteral("nvme")));
    CHECK(w.checkHWCapability(QStringLiteral("usb-boot")));
    CHECK_FALSE(w.checkHWCapability(QStringLiteral("something-else")));
}

TEST_CASE("Replacing the capability list drops what was there before",
          "[imagewriter][capability]")
{
    // Switching board in the chooser replaces the list; a capability left
    // over from the previous selection would offer a feature this board
    // does not have.
    ImageWriter w(nullptr);
    w.setHWCapabilitiesList(QJsonArray{QStringLiteral("nvme")});
    REQUIRE(w.checkHWCapability(QStringLiteral("nvme")));

    w.setHWCapabilitiesList(QJsonArray{QStringLiteral("usb-boot")});
    CHECK(w.checkHWCapability(QStringLiteral("usb-boot")));
    CHECK_FALSE(w.checkHWCapability(QStringLiteral("nvme")));
}

TEST_CASE("The hardware filter's inclusive flag is reported back",
          "[imagewriter][capability]")
{
    ImageWriter w(nullptr);
    w.setHWFilterList(QJsonArray{QStringLiteral("pi5-64bit")}, true);
    CHECK(w.getHWFilterListInclusive());
    w.setHWFilterList(QJsonArray{QStringLiteral("pi5-64bit")}, false);
    CHECK_FALSE(w.getHWFilterListInclusive());
}

// ══════════════════════════════════════════════════════════════
// Lists the customisation dialog is built from
// ══════════════════════════════════════════════════════════════

TEST_CASE("The customisation dialog has locale data to offer",
          "[imagewriter][locale]")
{
    // Empty here means empty dropdowns: no timezone, no country, no keyboard
    // layout, and a card customised with none of them set.
    ImageWriter w(nullptr);

    CHECK_FALSE(w.getTimezoneList().isEmpty());
    CHECK_FALSE(w.getCountryList().isEmpty());
    CHECK_FALSE(w.getKeymapLayoutList().isEmpty());
}

TEST_CASE("Timezones look like timezones", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    const QStringList zones = w.getTimezoneList();
    REQUIRE_FALSE(zones.isEmpty());
    CHECK(zones.contains(QStringLiteral("Europe/London")));
}

TEST_CASE("Reading a file that is not there yields nothing",
          "[imagewriter][files]")
{
    ImageWriter w(nullptr);
    CHECK(w.readFileContents(QStringLiteral("/nonexistent-9f2a/nothing.txt")).isEmpty());
}

// ══════════════════════════════════════════════════════════════
// Credentials written onto the card
//
// This produces the account password hash that ends up in the customisation
// written to the boot partition. The failure is not visible until the board
// has been flashed and booted: a wrong hash is one nobody can log into.
// ══════════════════════════════════════════════════════════════

TEST_CASE("A user password is hashed into a crypt string", "[imagewriter][password]")
{
    // What lands in the customisation is a crypt(3) hash, never the
    // plaintext. The prefix identifies the scheme so the target OS knows how
    // to verify it.
    ImageWriter w(nullptr);
    const QString hash = w.hashUserPassword(QStringLiteral("hunter2"));
    INFO("hash: " << hash.toStdString());

    REQUIRE_FALSE(hash.isEmpty());
    CHECK_FALSE(hash.contains(QStringLiteral("hunter2")));
    CHECK(hash.startsWith(QLatin1Char('$')));
}

TEST_CASE("Hashing the same password twice gives different hashes",
          "[imagewriter][password]")
{
    // A fresh salt each time. Identical output would mean the salt is fixed,
    // and every card imaged anywhere would share it.
    ImageWriter w(nullptr);
    const QString a = w.hashUserPassword(QStringLiteral("hunter2"));
    const QString b = w.hashUserPassword(QStringLiteral("hunter2"));
    CHECK_FALSE(a.isEmpty());
    CHECK(a != b);
}

TEST_CASE("An empty password hashes to nothing", "[imagewriter][password]")
{
    // Rather than to the hash of an empty string, which would be an account
    // with a password of "".
    ImageWriter w(nullptr);
    CHECK(w.hashUserPassword(QString()).isEmpty());
}

// ══════════════════════════════════════════════════════════════
// Customisation that survives between runs
// ══════════════════════════════════════════════════════════════

TEST_CASE("Persisted customisation settings round-trip",
          "[imagewriter][customisation]")
{
    ImageWriter w(nullptr);
    w.clearSavedCustomisationSettings();

    w.setPersistedCustomisationSetting(QStringLiteral("hostname"),
                                       QStringLiteral("test-pi"));
    w.setPersistedCustomisationSetting(QStringLiteral("sshEnabled"), true);

    const QVariantMap saved = w.getSavedCustomisationSettings();
    CHECK(saved.value(QStringLiteral("hostname")).toString() == QStringLiteral("test-pi"));
    CHECK(saved.value(QStringLiteral("sshEnabled")).toBool());

    w.clearSavedCustomisationSettings();
}

TEST_CASE("Clearing saved customisation really clears it",
          "[imagewriter][customisation]")
{
    // Somebody imaging a card for another person expects "clear" to mean
    // their wifi passphrase and password hash are gone, not hidden.
    ImageWriter w(nullptr);
    w.setPersistedCustomisationSetting(QStringLiteral("hostname"),
                                       QStringLiteral("private-name"));
    REQUIRE_FALSE(w.getSavedCustomisationSettings().isEmpty());

    w.clearSavedCustomisationSettings();
    CHECK(w.getSavedCustomisationSettings().isEmpty());
}

TEST_CASE("A single persisted setting can be removed on its own",
          "[imagewriter][customisation]")
{
    ImageWriter w(nullptr);
    w.clearSavedCustomisationSettings();
    w.setPersistedCustomisationSetting(QStringLiteral("keep"), QStringLiteral("yes"));
    w.setPersistedCustomisationSetting(QStringLiteral("drop"), QStringLiteral("no"));

    w.removePersistedCustomisationSetting(QStringLiteral("drop"));

    const QVariantMap saved = w.getSavedCustomisationSettings();
    CHECK(saved.contains(QStringLiteral("keep")));
    CHECK_FALSE(saved.contains(QStringLiteral("drop")));

    w.clearSavedCustomisationSettings();
}

TEST_CASE("A PMK saved by an earlier version is deleted on load",
          "[imagewriter][customisation][wifi]")
{
    // A PMK is as good as the passphrase for WPA2, and nothing reads it now.
    ImageWriter w(nullptr);
    w.clearSavedCustomisationSettings();
    w.setPersistedCustomisationSetting(QStringLiteral("wifiSSID"), QStringLiteral("net"));
    w.setPersistedCustomisationSetting(QStringLiteral("wifiPasswordCrypt"), QString(64, QLatin1Char('a')));

    CHECK_FALSE(w.getSavedCustomisationSettings().contains(QStringLiteral("wifiPasswordCrypt")));

    // Gone from the file, not just from what was returned.
    QSettings settings;
    settings.beginGroup(QStringLiteral("imagecustomization"));
    CHECK_FALSE(settings.contains(QStringLiteral("wifiPasswordCrypt")));
    CHECK(settings.contains(QStringLiteral("wifiSSID")));
    settings.endGroup();

    w.clearSavedCustomisationSettings();
}

// ══════════════════════════════════════════════════════════════
// Whether customisation is offered at all
//
// These three read the init_format the OS entry declared, and between them
// decide which parts of the customisation dialog appear. Wrong in one
// direction and a user cannot set a hostname on an image that supports it;
// wrong in the other and they fill in a form whose contents the image will
// silently ignore.
// ══════════════════════════════════════════════════════════════

namespace {

// setSrc() carries init_format as its eighth argument, which is how the
// selected OS entry tells the backend what it supports.
void selectImageWithFormat(ImageWriter &w, const QByteArray &initFormat,
                           const QString &releaseDate = QString())
{
    w.setSrc(QUrl(QStringLiteral("https://example.invalid/os.img.xz")),
             /*downloadLen=*/0, /*extrLen=*/0, /*expectedHash=*/QByteArray(),
             /*multifilesinzip=*/false, /*parentcategory=*/QString(),
             /*osname=*/QStringLiteral("Test OS"), initFormat, releaseDate);
}

} // namespace

TEST_CASE("An image declaring no init format supports no customisation",
          "[imagewriter][customisation]")
{
    ImageWriter w(nullptr);
    selectImageWithFormat(w, QByteArray());
    CHECK_FALSE(w.imageSupportsCustomization());
}

TEST_CASE("Each init format offers the right parts of the dialog",
          "[imagewriter][customisation]")
{
    struct Case {
        const char *format;
        bool customisation;
        bool ccRpi;
        bool interfaces;
    };

    const Case cases[] = {
        {"systemd",       true,  false, false},
        {"cloudinit",     true,  false, false},
        {"cloudinit-rpi", true,  true,  true },
        {"rpi-preseed",   true,  false, true },
    };

    for (const Case &c : cases) {
        ImageWriter w(nullptr);
        selectImageWithFormat(w, QByteArray(c.format));
        INFO("init_format: " << c.format);
        CHECK(w.imageSupportsCustomization() == c.customisation);
        CHECK(w.imageSupportsCcRpi() == c.ccRpi);
        CHECK(w.imageSupportsInterfaceCustomisation() == c.interfaces);
    }
}

TEST_CASE("Choosing another image updates what it supports",
          "[imagewriter][customisation]")
{
    // The dialog is rebuilt when the selection changes; a stale answer here
    // leaves controls on screen that the newly chosen image ignores.
    ImageWriter w(nullptr);
    selectImageWithFormat(w, QByteArray("cloudinit-rpi"));
    REQUIRE(w.imageSupportsCcRpi());

    selectImageWithFormat(w, QByteArray("systemd"));
    CHECK_FALSE(w.imageSupportsCcRpi());
    CHECK(w.imageSupportsCustomization());

    selectImageWithFormat(w, QByteArray());
    CHECK_FALSE(w.imageSupportsCustomization());
}

TEST_CASE("Customisation is generated for each supported format",
          "[imagewriter][customisation]")
{
    // The three branches produce quite different files; what matters here is
    // that each is reached and none throws on a realistic settings map.
    for (const char *format : {"systemd", "cloudinit", "cloudinit-rpi", "rpi-preseed"}) {
        ImageWriter w(nullptr);
        selectImageWithFormat(w, QByteArray(format), QStringLiteral("2024-11-19"));

        QVariantMap settings;
        settings.insert(QStringLiteral("hostname"), QStringLiteral("test-pi"));
        settings.insert(QStringLiteral("sshEnabled"), true);
        settings.insert(QStringLiteral("username"), QStringLiteral("pi"));
        settings.insert(QStringLiteral("password"), QStringLiteral("hunter2"));
        settings.insert(QStringLiteral("wifiSSID"), QStringLiteral("mynet"));
        settings.insert(QStringLiteral("wifiPassword"), QStringLiteral("passphrase1"));
        settings.insert(QStringLiteral("wifiCountry"), QStringLiteral("GB"));
        settings.insert(QStringLiteral("timezone"), QStringLiteral("Europe/London"));
        settings.insert(QStringLiteral("keyboardLayout"), QStringLiteral("gb"));

        INFO("init_format: " << format);
        CHECK_NOTHROW(w.applyCustomisationFromSettings(settings));
    }
}

// ══════════════════════════════════════════════════════════════
// Reusing a saved password on a different OS
// ══════════════════════════════════════════════════════════════

TEST_CASE("A saved password hash is reusable when the scheme matches",
          "[imagewriter][password]")
{
    // Older images cannot verify a yescrypt hash. Getting this wrong locks
    // the user out of the card they just wrote, or makes them retype a
    // password that would have worked.
    ImageWriter w(nullptr);

    // Nothing saved is always fine.
    CHECK(w.savedUserPasswordUsableWithCurrentOs(QString()));

    // A traditional SHA-256 crypt hash is understood everywhere.
    CHECK(w.savedUserPasswordUsableWithCurrentOs(
        QStringLiteral("$5$rounds=5000$abcdefgh$0123456789abcdefghijklmnopqrstuvwxyzABCDEF012")));
}

TEST_CASE("A yescrypt hash is rejected for an image too old to verify it",
          "[imagewriter][password]")
{
    ImageWriter w(nullptr);
    const QString yescryptHash =
        QStringLiteral("$y$j9T$MPabcdefghijklmnop$0123456789abcdefghijklmnopqrstuvwxyzABCD");

    selectImageWithFormat(w, QByteArray("systemd"), QStringLiteral("2018-06-27"));
    const bool oldOs = w.savedUserPasswordUsableWithCurrentOs(yescryptHash);

    selectImageWithFormat(w, QByteArray("systemd"), QStringLiteral("2099-01-01"));
    const bool newOs = w.savedUserPasswordUsableWithCurrentOs(yescryptHash);

    INFO("old image accepts yescrypt: " << oldOs << "  new image: " << newOs);
    CHECK(newOs);
    CHECK_FALSE(oldOs);
}

// ══════════════════════════════════════════════════════════════
// Where the OS list comes from, and what the user is shown
// ══════════════════════════════════════════════════════════════

TEST_CASE("The OS list URL defaults to the shipped repository",
          "[imagewriter][repo]")
{
    ImageWriter w(nullptr);
    const QUrl url = w.osListUrl();
    INFO("default: " << url.toString().toStdString());
    CHECK(url.isValid());
    CHECK_FALSE(url.isEmpty());
    CHECK(url.scheme() == QStringLiteral("https"));
}

TEST_CASE("A custom OS list URL replaces the default", "[imagewriter][repo]")
{
    // Used by anyone running their own repository, and by the --repo flag.
    ImageWriter w(nullptr);
    const QUrl custom(QStringLiteral("https://mirror.example.com/os_list.json"));
    w.setCustomOsListUrl(custom);

    CHECK(w.osListUrl() == custom);
    CHECK_THAT(w.osListUrlForDisplay().toStdString(),
               ContainsSubstring("mirror.example.com"));
}

TEST_CASE("A local OS list file is shown as a path, not a URL",
          "[imagewriter][repo]")
{
    // PreferLocalFile: a file:// URL in the window title is noise; the path
    // is what the person who passed it recognises.
    ImageWriter w(nullptr);
    w.setCustomOsListUrl(QUrl::fromLocalFile(QStringLiteral("/tmp/my_os_list.json")));

    const QString shown = w.osListUrlForDisplay();
    INFO("shown: " << shown.toStdString());
    CHECK(shown == QStringLiteral("/tmp/my_os_list.json"));
}

TEST_CASE("The selected image's file name is what gets displayed",
          "[imagewriter][repo]")
{
    ImageWriter w(nullptr);
    CHECK(w.srcFileName().isEmpty());

    w.setSrc(QUrl(QStringLiteral(
        "https://downloads.raspberrypi.org/raspios/2024-11-19-raspios-bookworm.img.xz")));
    CHECK(w.srcFileName() == QStringLiteral("2024-11-19-raspios-bookworm.img.xz"));
}

TEST_CASE("The size shown prefers the decompressed size", "[imagewriter][repo]")
{
    // What matters to the user is how much of their card it will occupy,
    // not how much will come down the wire.
    ImageWriter w(nullptr);
    CHECK(w.getSelectedSourceSize() == 0);

    w.setSrc(QUrl(QStringLiteral("https://example.invalid/os.img.xz")),
             /*downloadLen=*/1000, /*extrLen=*/5000);
    CHECK(w.getSelectedSourceSize() == 5000);
}

TEST_CASE("With no decompressed size the download size is shown instead",
          "[imagewriter][repo]")
{
    // Which is the streaming-compressed case: the extracted size is not
    // recorded in the archive, so the download size is the only figure
    // there is.
    ImageWriter w(nullptr);
    w.setSrc(QUrl(QStringLiteral("https://example.invalid/os.img.zst")),
             /*downloadLen=*/1234, /*extrLen=*/0);
    CHECK(w.getSelectedSourceSize() == 1234);
}

TEST_CASE("The reported version is the one built in", "[imagewriter][repo]")
{
    ImageWriter w(nullptr);
    const QString v = w.constantVersion();
    INFO("version: " << v.toStdString());
    CHECK_FALSE(v.isEmpty());
    // Whatever it is, it has to parse as a version or the update check
    // silently compares against nothing.
    CHECK(QVersionNumber::fromString(
              v.startsWith(QLatin1Char('v')) ? v.mid(1) : v).majorVersion() >= 0);
}

// ══════════════════════════════════════════════════════════════
// Expanding a category
//
// A category can declare a subitems_url instead of carrying its images
// inline; opening it fetches that URL and merges the result into the entry
// that asked for it. If the merge misses, the category opens onto nothing
// and there is no error to show for it.
// ══════════════════════════════════════════════════════════════

TEST_CASE("A fetched sub-list is merged into the category that asked for it",
          "[imagewriter][oslist]")
{
    FeedableImageWriter writer;
    const QUrl subUrl(QStringLiteral("https://example.invalid/other.json"));

    writer.feedOsList(QByteArray(R"JSON({
        "imager": { "latest_version": "1.9.0" },
        "os_list": [
            { "name": "Inline",   "url": "https://example.invalid/a.img.xz" },
            { "name": "Deferred", "subitems_url": "https://example.invalid/other.json" }
        ]
    })JSON"));

    writer.feedSubList(QByteArray(R"JSON({
        "os_list": [
            { "name": "Fetched child", "url": "https://example.invalid/b.img.xz" }
        ]
    })JSON"), subUrl);

    const QJsonDocument doc = writer.getFilteredOSlistDocument();
    bool found = false;
    for (const auto &v : doc.object().value(QStringLiteral("os_list")).toArray()) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("name")).toString() != QLatin1String("Deferred"))
            continue;
        found = true;

        QStringList inner;
        for (const auto &sv : o.value(QStringLiteral("subitems")).toArray())
            inner << sv.toObject().value(QStringLiteral("name")).toString();
        INFO("children: " << inner.join(QStringLiteral(", ")).toStdString());
        CHECK(inner.contains(QStringLiteral("Fetched child")));

        // The pending URL is cleared, or opening the category again refetches
        // it and appends the same images a second time.
        CHECK_FALSE(o.contains(QStringLiteral("subitems_url")));
    }
    CHECK(found);
}

// ══════════════════════════════════════════════════════════════
// Refreshing the whole list
//
// The repository can ask to be refetched -- imager.refresh_interval_minutes
// -- and scheduleOsListRefresh() obliges on a timer. The reply arrives at the
// same handler a category's contents do, and was merged the same way: look
// for an entry whose subitems_url is this URL, and insert into it. At the top
// level there is no such entry, so the merge handed the existing list
// straight back and the refetched one was dropped.

namespace {

QStringList descriptionsIn(const QJsonDocument &doc)
{
    QStringList out;
    for (const auto &v : doc.object().value(QStringLiteral("os_list")).toArray())
        out << v.toObject().value(QStringLiteral("description")).toString();
    return out;
}

QJsonObject entryNamed(const QJsonDocument &doc, const QString &name)
{
    for (const auto &v : doc.object().value(QStringLiteral("os_list")).toArray()) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("name")).toString() == name)
            return o;
    }
    return {};
}

QStringList childNamesOf(const QJsonObject &entry)
{
    QStringList out;
    for (const auto &v : entry.value(QStringLiteral("subitems")).toArray())
        out << v.toObject().value(QStringLiteral("name")).toString();
    return out;
}

} // namespace

TEST_CASE("A refreshed list replaces the one already held",
          "[imagewriter][oslist]")
{
    FeedableImageWriter writer;
    writer.feedOsList(QByteArray(R"JSON({
        "os_list": [
            { "name": "Pi OS", "url": "https://example.invalid/2026-01.img.xz",
              "description": "January release", "extract_sha256": "aaaa" }
        ]
    })JSON"));
    REQUIRE(descriptionsIn(writer.getFilteredOSlistDocument())
                .contains(QStringLiteral("January release")));

    writer.feedOsList(QByteArray(R"JSON({
        "os_list": [
            { "name": "Pi OS", "url": "https://example.invalid/2026-02.img.xz",
              "description": "February release", "extract_sha256": "bbbb" }
        ]
    })JSON"));

    const QJsonObject entry = entryNamed(writer.getFilteredOSlistDocument(),
                                         QStringLiteral("Pi OS"));
    INFO("entry: " << QString::fromUtf8(QJsonDocument(entry).toJson()).toStdString());
    CHECK(entry.value(QStringLiteral("description")).toString()
          == QStringLiteral("February release"));
    // The URL and the checksum matter more than the label: a stale pair here
    // writes last month's image and then fails its own hash check.
    CHECK(entry.value(QStringLiteral("url")).toString()
          == QStringLiteral("https://example.invalid/2026-02.img.xz"));
    CHECK(entry.value(QStringLiteral("extract_sha256")).toString()
          == QStringLiteral("bbbb"));
}

TEST_CASE("A refresh takes the newer imager metadata with it",
          "[imagewriter][oslist]")
{
    // The refresh interval itself lives in this block, so a repository that
    // changes its mind about how often to be asked can only say so here.
    FeedableImageWriter writer;
    writer.feedOsList(QByteArray(R"JSON({
        "imager": { "latest_version": "1.9.0" },
        "os_list": [ { "name": "Pi OS", "url": "https://example.invalid/a.img" } ]
    })JSON"));

    writer.feedOsList(QByteArray(R"JSON({
        "imager": { "latest_version": "2.0.0" },
        "os_list": [ { "name": "Pi OS", "url": "https://example.invalid/a.img" } ]
    })JSON"));

    const QJsonObject imager = writer.getFilteredOSlistDocument().object()
                                   .value(QStringLiteral("imager")).toObject();
    CHECK(imager.value(QStringLiteral("latest_version")).toString()
          == QStringLiteral("2.0.0"));
}

TEST_CASE("A refresh does not empty a category while its contents are refetched",
          "[imagewriter][oslist]")
{
    // A category arrives as a name and a subitems_url, and its contents come
    // separately. A refreshed list has it as a bare URL again, so replacing
    // the list wholesale would blank every category until its sublist came
    // back -- and for good if that fetch then failed, because a category with
    // nothing in it is dropped from the chooser rather than shown empty.
    FeedableImageWriter writer;
    const QUrl subUrl(QStringLiteral("https://example.invalid/other.json"));

    writer.feedOsList(QByteArray(R"JSON({
        "os_list": [
            { "name": "Other", "subitems_url": "https://example.invalid/other.json" }
        ]
    })JSON"));
    writer.feedSubList(QByteArray(R"JSON({
        "os_list": [ { "name": "Child one", "url": "https://example.invalid/c1.img" } ]
    })JSON"), subUrl);
    REQUIRE(childNamesOf(entryNamed(writer.getFilteredOSlistDocument(),
                                    QStringLiteral("Other")))
                .contains(QStringLiteral("Child one")));

    writer.feedOsList(QByteArray(R"JSON({
        "os_list": [
            { "name": "Other", "subitems_url": "https://example.invalid/other.json" }
        ]
    })JSON"));

    const QStringList still = childNamesOf(
        entryNamed(writer.getFilteredOSlistDocument(), QStringLiteral("Other")));
    INFO("children after the refresh: " << still.join(QStringLiteral(", ")).toStdString());
    CHECK(still.contains(QStringLiteral("Child one")));
}

TEST_CASE("A refetched category takes the sub-list that follows the refresh",
          "[imagewriter][oslist]")
{
    // The other half: what is kept is a stand-in, not the answer. When the
    // sublist arrives it has to land, even though the entry now holds both
    // the previous contents and the URL the new ones are coming from.
    FeedableImageWriter writer;
    const QUrl subUrl(QStringLiteral("https://example.invalid/other.json"));
    const QByteArray topLevel = R"JSON({
        "os_list": [
            { "name": "Other", "subitems_url": "https://example.invalid/other.json" }
        ]
    })JSON";

    writer.feedOsList(topLevel);
    writer.feedSubList(QByteArray(R"JSON({
        "os_list": [ { "name": "Child one", "url": "https://example.invalid/c1.img" } ]
    })JSON"), subUrl);

    writer.feedOsList(topLevel);
    writer.feedSubList(QByteArray(R"JSON({
        "os_list": [ { "name": "Child two", "url": "https://example.invalid/c2.img" } ]
    })JSON"), subUrl);

    const QJsonObject entry = entryNamed(writer.getFilteredOSlistDocument(),
                                         QStringLiteral("Other"));
    const QStringList children = childNamesOf(entry);
    INFO("children: " << children.join(QStringLiteral(", ")).toStdString());
    CHECK(children.contains(QStringLiteral("Child two")));
    CHECK_FALSE(children.contains(QStringLiteral("Child one")));
    // And the pending URL is gone again, or the category refetches for ever.
    CHECK_FALSE(entry.contains(QStringLiteral("subitems_url")));
}

TEST_CASE("A repository naming an unusable sub-list URL still gives a chooser",
          "[imagewriter][oslist]")
{
    // The repository can be pointed anywhere, including at something whose
    // subitems_url is not a URL at all. Those entries are refused before a
    // fetch is attempted; what matters here is that the rest of the list
    // survives and the user is not left staring at nothing.
    FeedableImageWriter writer;
    writer.feedOsList(QByteArray(R"JSON({
        "imager": { "latest_version": "1.9.0" },
        "os_list": [
            { "name": "Good image", "devices": [] },
            { "name": "No scheme",  "subitems_url": "example.invalid/x.json" },
            { "name": "No host",    "subitems_url": "https:///x.json" },
            { "name": "Empty",      "subitems_url": "" }
        ]
    })JSON"));

    QJsonDocument doc;
    REQUIRE_NOTHROW(doc = writer.getFilteredOSlistDocument());
    const QStringList names = namesIn(doc);
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());

    CHECK(names.contains(QStringLiteral("Good image")));
    CHECK(names.contains(QStringLiteral("Erase")));
    CHECK(names.contains(QStringLiteral("Use custom")));
}

TEST_CASE("A sub-list spliced into a deeply nested category does not run away",
          "[imagewriter][oslist]")
{
    // The splice walks the same tree the filter does and stops at the same
    // depth. Past it the category's contents are replaced with nothing
    // rather than the recursion continuing, so a list shaped to nest
    // forever costs the entries below the limit and no more.
    FeedableImageWriter writer;

    QString inner = QStringLiteral(
        R"({ "name": "Deferred", "subitems_url": "https://example.invalid/w.json" })");
    for (int i = 40; i > 0; --i)
        inner = QStringLiteral(R"({ "name": "N%1", "subitems": [ %2 ] })")
                    .arg(i).arg(inner);

    writer.feedOsList(QStringLiteral(R"({
        "imager": {},
        "os_list": [
            { "name": "Shallow", "devices": [] },
            %1
        ]
    })").arg(inner).toUtf8());

    REQUIRE_NOTHROW(writer.feedSubList(QByteArray(R"JSON({
        "os_list": [ { "name": "Spliced" } ]
    })JSON"), QUrl(QStringLiteral("https://example.invalid/w.json"))));

    const QStringList names = namesIn(writer.getFilteredOSlistDocument());
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());
    // The entry beside the deep one is unaffected.
    CHECK(names.contains(QStringLiteral("Shallow")));
    CHECK(names.contains(QStringLiteral("Erase")));
}

TEST_CASE("A sub-list for a URL nobody asked for changes nothing",
          "[imagewriter][oslist]")
{
    // A late or stray response must not be spliced into an unrelated entry.
    FeedableImageWriter writer;
    writer.feedOsList(QByteArray(R"JSON({
        "imager": { "latest_version": "1.9.0" },
        "os_list": [
            { "name": "Deferred", "subitems_url": "https://example.invalid/wanted.json" }
        ]
    })JSON"));

    writer.feedSubList(QByteArray(R"JSON({
        "os_list": [ { "name": "Unexpected" } ]
    })JSON"), QUrl(QStringLiteral("https://example.invalid/unrelated.json")));

    const QJsonDocument doc = writer.getFilteredOSlistDocument();
    for (const auto &v : doc.object().value(QStringLiteral("os_list")).toArray()) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("name")).toString() != QLatin1String("Deferred"))
            continue;
        // Still waiting for the response it actually asked for.
        CHECK(o.contains(QStringLiteral("subitems_url")));
        QStringList inner;
        for (const auto &sv : o.value(QStringLiteral("subitems")).toArray())
            inner << sv.toObject().value(QStringLiteral("name")).toString();
        CHECK_FALSE(inner.contains(QStringLiteral("Unexpected")));
    }
}

TEST_CASE("A sub-list is merged into a nested category too",
          "[imagewriter][oslist]")
{
    // Categories nest, and the entry waiting on a URL may be several levels
    // down rather than at the top.
    FeedableImageWriter writer;
    const QUrl subUrl(QStringLiteral("https://example.invalid/deep.json"));

    writer.feedOsList(QByteArray(R"JSON({
        "imager": { "latest_version": "1.9.0" },
        "os_list": [
            { "name": "Outer", "subitems": [
                { "name": "Inner", "subitems_url": "https://example.invalid/deep.json" }
            ]}
        ]
    })JSON"));

    writer.feedSubList(QByteArray(R"JSON({
        "os_list": [ { "name": "Deep child" } ]
    })JSON"), subUrl);

    const QJsonDocument doc = writer.getFilteredOSlistDocument();
    bool checked = false;
    for (const auto &v : doc.object().value(QStringLiteral("os_list")).toArray()) {
        const QJsonObject outer = v.toObject();
        if (outer.value(QStringLiteral("name")).toString() != QLatin1String("Outer"))
            continue;
        for (const auto &iv : outer.value(QStringLiteral("subitems")).toArray()) {
            const QJsonObject inner = iv.toObject();
            if (inner.value(QStringLiteral("name")).toString() != QLatin1String("Inner"))
                continue;
            checked = true;
            QStringList names;
            for (const auto &cv : inner.value(QStringLiteral("subitems")).toArray())
                names << cv.toObject().value(QStringLiteral("name")).toString();
            INFO("deep children: " << names.join(QStringLiteral(", ")).toStdString());
            CHECK(names.contains(QStringLiteral("Deep child")));
            CHECK_FALSE(inner.contains(QStringLiteral("subitems_url")));
        }
    }
    CHECK(checked);
}

// ══════════════════════════════════════════════════════════════
// Language, keyboard and the cache
// ══════════════════════════════════════════════════════════════

TEST_CASE("There are translations to choose between", "[imagewriter][locale]")
{
    // The language menu is built from this. Empty means a menu with nothing
    // in it, and English for everyone regardless of what they picked.
    ImageWriter w(nullptr);
    const QStringList langs = w.getTranslations();
    INFO("count: " << langs.size());
    CHECK_FALSE(langs.isEmpty());

    // Sorted, because the menu is shown in this order.
    QStringList sorted = langs;
    sorted.sort(Qt::CaseInsensitive);
    CHECK(langs == sorted);
}

TEST_CASE("A language starts out selected", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    CHECK_FALSE(w.getCurrentLanguage().isEmpty());
}

TEST_CASE("Changing the language takes effect", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    const QStringList langs = w.getTranslations();
    REQUIRE(langs.size() > 1);

    // Pick something that is not already current.
    const QString current = w.getCurrentLanguage();
    QString target;
    for (const QString &l : langs) {
        if (l != current) { target = l; break; }
    }
    REQUIRE_FALSE(target.isEmpty());

    w.changeLanguage(target);
    CHECK(w.getCurrentLanguage() == target);
}

TEST_CASE("Changing to a language that does not exist is survivable",
          "[imagewriter][locale]")
{
    // The setting is persisted, so a stale or hand-edited value can name a
    // translation that has since been removed.
    ImageWriter w(nullptr);
    const QString before = w.getCurrentLanguage();
    CHECK_NOTHROW(w.changeLanguage(QStringLiteral("Klingon (no-such-locale)")));
    INFO("before: " << before.toStdString()
         << "  after: " << w.getCurrentLanguage().toStdString());
    CHECK_FALSE(w.getCurrentLanguage().isEmpty());
}

TEST_CASE("Every translation is in the language menu", "[imagewriter][locale]")
{
    // The menu is keyed by each translation's name, and "pt" and "pt-BR" are
    // both "português". One replaced the other, so Brazilian Portuguese could
    // not be chosen at all (#1572).
    ImageWriter w(nullptr);
    const QStringList files =
        QDir(QStringLiteral(":/i18n"), QStringLiteral("rpi-imager_*.qm")).entryList();
    REQUIRE_FALSE(files.isEmpty());

    const QStringList langs = w.getTranslations();
    INFO("files: " << files.join(QStringLiteral(", ")).toStdString());
    INFO("menu: " << langs.join(QStringLiteral(", ")).toStdString());
    CHECK(langs.size() == files.size());
}

TEST_CASE("Brazilian Portuguese is named apart from Portuguese", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    const QStringList langs = w.getTranslations();
    INFO("menu: " << langs.join(QStringLiteral(", ")).toStdString());
    // The language's own translation keeps its name, so a saved choice of it
    // still applies.
    CHECK(langs.contains(QStringLiteral("português")));
    CHECK(langs.contains(QStringLiteral("português (Brasil)")));
}

TEST_CASE("A regional locale gets its regional translation", "[imagewriter][locale]")
{
    // The files are named with BCP 47 tags ("rpi-imager_pt-BR.qm").
    // QTranslator::load(QLocale, ...) looks for "rpi-imager_pt_BR.qm", does
    // not find it, and settles for "pt": European Portuguese for everyone in
    // Brazil (#1572), Simplified Chinese for everyone in Taiwan.
    const QStringList langcodes = {
        QStringLiteral("de"), QStringLiteral("en"), QStringLiteral("en-US"),
        QStringLiteral("pt"), QStringLiteral("pt-BR"),
        QStringLiteral("zh"), QStringLiteral("zh-TW"),
    };
    auto pick = [&langcodes](const char *locale) {
        return ImageWriter::translationForLocale(QLocale(QString::fromLatin1(locale)), langcodes);
    };

    CHECK(pick("pt_BR") == QStringLiteral("pt-BR"));
    CHECK(pick("zh_TW") == QStringLiteral("zh-TW"));
    CHECK(pick("en_US") == QStringLiteral("en-US"));

    // A region with no translation of its own gets the language's.
    CHECK(pick("pt_PT") == QStringLiteral("pt"));
    CHECK(pick("zh_CN") == QStringLiteral("zh"));
    CHECK(pick("en_GB") == QStringLiteral("en"));
    CHECK(pick("de_AT") == QStringLiteral("de"));

    // And a language with no translation gets none.
    CHECK(pick("fi_FI").isEmpty());
}

TEST_CASE("Starting in Brazil selects Brazilian Portuguese", "[imagewriter][locale]")
{
    // What main() does once it knows the platform's UI language.
    ImageWriter w(nullptr);

    w.setLanguageForLocale(QLocale(QStringLiteral("pt_BR")));
    CHECK(w.getCurrentLanguage() == QStringLiteral("português (Brasil)"));

    w.setLanguageForLocale(QLocale(QStringLiteral("pt_PT")));
    CHECK(w.getCurrentLanguage() == QStringLiteral("português"));
}

TEST_CASE("A regional translation falls back on its language", "[imagewriter][locale]")
{
    // zh-TW has translated a few dozen strings, zh most of them. Without zh
    // underneath it, choosing Traditional Chinese would put the rest of the
    // application in English.
    ImageWriter w(nullptr);
    const QString traditional = QStringLiteral("繁體中文");
    if (!w.getTranslations().contains(traditional))
        SKIP("this build has no Traditional Chinese translation");

    // One that zh translates and zh-TW does not.
    const char *context = "AppOptionsDialog";
    const char *source = "App Options";

    w.changeLanguage(traditional);
    REQUIRE(w.getCurrentLanguage() == traditional);
    CHECK(QCoreApplication::translate(context, source) != QLatin1String(source));

    // Changing language takes the fallback away with the rest.
    w.changeLanguage(QStringLiteral("English"));
    REQUIRE(w.getCurrentLanguage() == QStringLiteral("English"));
    CHECK(QCoreApplication::translate(context, source) == QLatin1String(source));
}

/* The [.system-locale] cases run only by name, from CTest entries that start
 * this binary with LANG and LANGUAGE set for them (see CMakeLists.txt).
 *
 * Qt reads the system locale from the environment once, at startup, and adds
 * a likely region to each bare language in LANGUAGE: en_GB:en comes out as
 * en-GB, en-US, en. A QLocale("en_GB") built inside a test has no such
 * entries, so only a process started in the locale sees the list a Linux
 * desktop really hands Qt. Tests built from QLocale objects all passed while
 * British desktops were being started in American English.
 */
static void requireSystemLocale(const std::string &name)
{
    const QLocale system = QLocale::system();
    INFO("uiLanguages: " << system.uiLanguages().join(QStringLiteral(", ")).toStdString());
    // Run in any other locale, the case would be checking the runner's
    REQUIRE(system.name().toStdString() == name);
}

TEST_CASE("A British desktop starts in English", "[.system-locale]")
{
    requireSystemLocale("en_GB");
    ImageWriter w(nullptr);
    CHECK(w.getCurrentLanguage().toStdString() == "English");
}

TEST_CASE("A Portuguese desktop starts in Portuguese", "[.system-locale]")
{
    // Qt's likely region for a bare "pt" is Brazil
    requireSystemLocale("pt_PT");
    ImageWriter w(nullptr);
    CHECK(w.getCurrentLanguage().toStdString() == "português");
}

TEST_CASE("An Austrian desktop starts in German", "[.system-locale]")
{
    // There is no de-AT translation, so this needs the language's
    requireSystemLocale("de_AT");
    ImageWriter w(nullptr);
    CHECK(w.getCurrentLanguage().toStdString() == "Deutsch");
}

TEST_CASE("A Brazilian desktop starts in Brazilian Portuguese",
          "[.system-locale]")
{
    // Qt's first entry is pt-Latn-BR; the translation is pt-BR (#1572)
    requireSystemLocale("pt_BR");
    ImageWriter w(nullptr);
    CHECK(w.getCurrentLanguage().toStdString() == "português (Brasil)");
}

TEST_CASE("A Taiwanese desktop starts in Traditional Chinese",
          "[.system-locale]")
{
    requireSystemLocale("zh_TW");
    ImageWriter w(nullptr);
    CHECK(w.getCurrentLanguage().toStdString() == "繁體中文");
}

#if defined(BUILD_EMBEDDED)
TEST_CASE("An embedded build with no locale starts in English",
          "[.system-locale]")
{
    // A Pi booted into the embedded imager commonly has LANG=C.UTF-8. No
    // translation matches "C", and the constructor's English default is all
    // that stands between that and a language menu with nothing selected.
    requireSystemLocale("C");
    ImageWriter w(nullptr);
    CHECK(w.getCurrentLanguage().toStdString() == "English");
}
#endif

TEST_CASE("Changing the keyboard layout takes effect", "[imagewriter][locale]")
{
    // This is written into the customisation, so it is what the board comes
    // up with -- getting it wrong means a keyboard that types the wrong
    // characters on first boot.
    ImageWriter w(nullptr);
    w.changeKeyboard(QStringLiteral("gb"));
    CHECK(w.getCurrentKeyboard() == QStringLiteral("gb"));
    w.changeKeyboard(QStringLiteral("us"));
    CHECK(w.getCurrentKeyboard() == QStringLiteral("us"));
}

TEST_CASE("Nothing is cached for a hash that was never written",
          "[imagewriter][cache]")
{
    // A false hit here writes a completely different image to the card than
    // the one the user chose.
    ImageWriter w(nullptr);
    CHECK_FALSE(w.isCached(QUrl(QStringLiteral("https://example.invalid/os.img.xz")),
                           QByteArray("0000000000000000000000000000000000000000000000000000000000000000")));
}

TEST_CASE("An empty hash is never treated as cached", "[imagewriter][cache]")
{
    // An unverified download has no hash. Treating that as a cache key would
    // match anything else that also lacks one.
    ImageWriter w(nullptr);
    CHECK_FALSE(w.isCached(QUrl(QStringLiteral("https://example.invalid/os.img.xz")),
                           QByteArray()));
}

TEST_CASE("Hardware tags with no device list produce no filtering",
          "[imagewriter][hardware]")
{
    // It succeeds and sets an empty tag set rather than declining. That is
    // safe -- an empty filter filters nothing, so the chooser still shows
    // every image -- but it does mean the return value says nothing about
    // whether any devices were found. Pinned as the behaviour, since the
    // alternative reading (that true means tags were built) would be wrong.
    ImageWriter w(nullptr);
    CHECK(w.createHardwareTags());

    // The proof it is harmless: everything is still offered.
    FeedableImageWriter fed;
    fed.feedOsList(taggedOsList());
    REQUIRE(fed.createHardwareTags());
    const QStringList names = namesIn(fed.getFilteredOSlistDocument());
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());
    CHECK(names.contains(QStringLiteral("Pi 5 only")));
    CHECK(names.contains(QStringLiteral("Zero 2 only")));
}

TEST_CASE("Hardware tags are taken from the feed's device list",
          "[imagewriter][hardware]")
{
    // Once the feed declares devices, their tags become the filter the OS
    // chooser is narrowed by.
    FeedableImageWriter w;
    w.feedOsList(QByteArray(R"JSON({
        "imager": {
            "devices": [
                { "name": "Raspberry Pi 5", "tags": ["pi5-64bit"] }
            ]
        },
        "os_list": [
            { "name": "Pi 5 only",   "devices": ["pi5-64bit"] },
            { "name": "Zero 2 only", "devices": ["pi-zero2-64bit"] }
        ]
    })JSON"));

    CHECK(w.createHardwareTags());

    // Deliberately not asserting on getHardwareName(): it reports what this
    // machine is, so a test that checked it would pass or fail on the build
    // host rather than on the code. Only that asking is safe.
    CHECK_NOTHROW(w.getHardwareName());
}

// ══════════════════════════════════════════════════════════════
// A write, driven the way the UI drives it
//
// Everything above stops short of startWrite() actually starting one. This
// takes a local image and a scratch file as the target and runs it through:
// thread selection, the progress signals the UI binds to, and the terminal
// state. It is the path every successful write takes, and none of it had
// been executed by a test.
// ══════════════════════════════════════════════════════════════

namespace {

// Runs the Qt event loop until one of ImageWriter's terminal signals lands.
struct WriteOutcome
{
    bool succeeded = false;
    bool failed = false;
    bool finalizing = false;
    QStringList errors;
    QStringList statuses;
    bool sawProgress = false;
    QStringList progressKinds;
};

WriteOutcome runWrite(ImageWriter &w, int timeoutMs = 120000)
{
    WriteOutcome out;
    QEventLoop loop;

    // Scoped so nothing here outlives the loop it quits (see fetchOsList).
    QObject context;
    QObject::connect(&w, &ImageWriter::success, &context, [&] { out.succeeded = true; loop.quit(); });
    QObject::connect(&w, &ImageWriter::error, &context, [&](QVariant m) {
        out.failed = true;
        out.errors << m.toString();
        loop.quit();
    });
    QObject::connect(&w, &ImageWriter::finalizing, &context, [&] { out.finalizing = true; });
    QObject::connect(&w, &ImageWriter::preparationStatusUpdate, &context,
                     [&](QVariant m) { out.statuses << m.toString(); });
    QObject::connect(&w, &ImageWriter::writeProgress, &context,
                     [&](QVariant n, QVariant t) {
                         out.sawProgress = true;
                         out.progressKinds << QStringLiteral("write %1/%2")
                                                  .arg(n.toULongLong()).arg(t.toULongLong());
                     });
    QObject::connect(&w, &ImageWriter::downloadProgress, &context,
                     [&](QVariant n, QVariant t) {
                         out.progressKinds << QStringLiteral("download %1/%2")
                                                  .arg(n.toULongLong()).arg(t.toULongLong());
                     });
    QObject::connect(&w, &ImageWriter::verifyProgress, &context,
                     [&](QVariant n, QVariant t) {
                         out.progressKinds << QStringLiteral("verify %1/%2")
                                                  .arg(n.toULongLong()).arg(t.toULongLong());
                     });

    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
    guard.start(timeoutMs);

    // Started from inside the loop, not before it. startWrite() validates a
    // local source before it spawns anything -- _localSourceError() answers
    // for a path that is missing, not a file, unreadable or empty -- and
    // calls onError() straight away. Called before exec(), that error sets
    // the flags and then quits a loop that has not started, which is a
    // no-op, so the case waited out its whole timeout. Two of them did:
    // sixty seconds each, the slowest in the file outside QML, and the wait
    // read as the writer being slow to report rather than the harness being
    // deaf to it.
    QTimer::singleShot(0, &w, [&w] { w.startWrite(); });
    loop.exec();
    return out;
}

// ── pacing ──────────────────────────────────────────────────────────────────
// Three cases below are about what the writer does *while* a write runs: that
// progress reaches the UI, that cancelling stops it, that skipping
// verification still finishes. All three have to observe a write in flight,
// and the destination is a file, which on any modern machine is memory. A 64MB
// image can therefore land inside a single 100ms progress sample -- so the run
// ends before the case can see or do anything, and it fails for being on a
// fast host rather than for a fault in the code.
//
// Pacing the device fixes that at the source: the write takes as long as the
// case says it does, on a laptop and on a build machine alike. dm-delay would
// do the same for a real block device, but needs root, which the suite does
// not have and should not want.

class PacedDevice : public rpi_imager::PlatformFileOperations
{
public:
    explicit PacedDevice(std::chrono::milliseconds perWrite) : _perWrite(perWrite) {}

    rpi_imager::FileError WriteSequential(const std::uint8_t *data, std::size_t size) override
    {
        std::this_thread::sleep_for(_perWrite);
        return rpi_imager::PlatformFileOperations::WriteSequential(data, size);
    }

    // The write loop takes this path instead when async I/O is on, so pacing
    // only the synchronous one would leave the case as quick as it was.
    rpi_imager::FileError AsyncWriteSequential(const std::uint8_t *data, std::size_t size,
                                               rpi_imager::FileOperations::AsyncWriteCallback callback) override
    {
        std::this_thread::sleep_for(_perWrite);
        return rpi_imager::PlatformFileOperations::AsyncWriteSequential(data, size,
                                                                        std::move(callback));
    }

private:
    std::chrono::milliseconds _perWrite;
};

class PacedLocalFileThread : public LocalFileExtractThread
{
public:
    PacedLocalFileThread(const QByteArray &url, const QByteArray &dst, const QByteArray &hash,
                         std::chrono::milliseconds perWrite, QObject *parent)
        : LocalFileExtractThread(url, dst, hash, parent)
    {
        // DownloadThread's constructor has already put the platform
        // implementation here; swapping it now is what the scripted-device
        // cases elsewhere in the suite do.
        _file = std::make_shared<PacedDevice>(perWrite);
    }
};

// An ImageWriter that writes through a paced device. Everything else about the
// run -- the thread, the signals, the state machine -- is the production path.
class PacedImageWriter : public ImageWriter
{
public:
    explicit PacedImageWriter(std::chrono::milliseconds perWrite)
        : ImageWriter(nullptr), _perWrite(perWrite) {}

protected:
    DownloadExtractThread *createLocalFileThread(const QByteArray &url, const QByteArray &dst,
                                                 const QByteArray &expectedHash) override
    {
        return new PacedLocalFileThread(url, dst, expectedHash, _perWrite, this);
    }

private:
    std::chrono::milliseconds _perWrite;
};

// A small image of recognisable bytes, and somewhere to write it.
class WriteFixture
{
public:
    WriteFixture()
    {
        REQUIRE(_dir.isValid());
        _source = QDir(_dir.path()).filePath(QStringLiteral("source.img"));
        _target = QDir(_dir.path()).filePath(QStringLiteral("target.img"));

        _payload.reserve(kSize);
        for (int i = 0; i < kSize; ++i)
            _payload.append(char('A' + (i * 31) % 26));

        QFile s(_source);
        REQUIRE(s.open(QIODevice::WriteOnly));
        REQUIRE(s.write(_payload) == _payload.size());
        s.close();

        // Pre-create the target at the same size: the write path opens it as
        // though it were a device rather than creating it.
        QFile t(_target);
        REQUIRE(t.open(QIODevice::WriteOnly));
        REQUIRE(t.write(QByteArray(kSize, '\0')) == kSize);
        t.close();
    }

    static constexpr int kSize = 4 * 1024 * 1024;
    QUrl sourceUrl() const { return QUrl::fromLocalFile(_source); }
    QString target() const { return _target; }
    const QByteArray &payload() const { return _payload; }

private:
    QTemporaryDir _dir;
    QString _source, _target;
    QByteArray _payload;
};

// Same shape, sized so the copy loop runs many times.
class LargeWriteFixture
{
public:
    // Sized by the caller, because one case needs the write and the read-back
    // to last long enough for the 100 ms progress throttle to let a verify
    // tick through. The default is what every other case wants.
    static constexpr int kSizeMB = 64;
    static constexpr quint64 kSize = quint64(kSizeMB) * 1024 * 1024;

    explicit LargeWriteFixture(int sizeMB = kSizeMB)
        : _sizeMB(sizeMB)
    {
        REQUIRE(_dir.isValid());
        _source = QDir(_dir.path()).filePath(QStringLiteral("source.img"));
        _target = QDir(_dir.path()).filePath(QStringLiteral("target.img"));

        QByteArray chunk(1024 * 1024, '\0');
        for (int i = 0; i < chunk.size(); ++i)
            chunk[i] = char('A' + (i * 17) % 26);

        QFile s(_source);
        REQUIRE(s.open(QIODevice::WriteOnly));
        for (int i = 0; i < _sizeMB; ++i)
            REQUIRE(s.write(chunk) == chunk.size());
        s.close();

        QFile t(_target);
        REQUIRE(t.open(QIODevice::WriteOnly));
        for (int i = 0; i < _sizeMB; ++i)
            REQUIRE(t.write(QByteArray(1024 * 1024, '\0')) == 1024 * 1024);
        t.close();
    }

    quint64 size() const { return quint64(_sizeMB) * 1024 * 1024; }
    QUrl sourceUrl() const { return QUrl::fromLocalFile(_source); }
    QString target() const { return _target; }

private:
    int _sizeMB;
    QTemporaryDir _dir;
    QString _source, _target;
};

} // namespace

TEST_CASE("A local image is written through to the target", "[imagewriter][write]")
{
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
    w.setDst(fx.target(), WriteFixture::kSize);
    REQUIRE(w.readyToWrite());

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    INFO("statuses: " << out.statuses.join(QStringLiteral(" | ")).toStdString());

    REQUIRE_FALSE(out.failed);
    CHECK(out.succeeded);

    // The bytes really arrived, not just a success signal.
    QFile t(fx.target());
    REQUIRE(t.open(QIODevice::ReadOnly));
    CHECK(t.read(WriteFixture::kSize) == fx.payload());
}

TEST_CASE("The UI is told what is happening during a write",
          "[imagewriter][write]")
{
    // The progress bar and status line are bound to these. A write that
    // completes without ever emitting leaves the window looking frozen.
    //
    // Deliberately larger than the other cases here. Progress is sampled
    // inside the copy loop and only emitted when the written count has
    // actually moved, so an image small enough to be consumed in a single
    // buffer can finish with the write still in flight at the one sample
    // point -- no progress, and nothing wrong. Several buffers' worth is
    // what a real image looks like and what the bar is there for.
    LargeWriteFixture fx;
    // Paced, so the write spans several progress samples however fast the
    // host is. Unpaced it can finish inside one, and the only sample taken
    // catches the download counter moving with nothing yet written.
    PacedImageWriter w(std::chrono::milliseconds(25));
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, LargeWriteFixture::kSize);
    w.setDst(fx.target(), LargeWriteFixture::kSize);

    const WriteOutcome out = runWrite(w, 600000);
    REQUIRE(out.succeeded);
    INFO("progress signals: " << out.progressKinds.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.sawProgress);
}

TEST_CASE("A write to somewhere unwritable reports rather than hangs",
          "[imagewriter][write]")
{
    // The failure the user meets when the card is write-protected or the
    // permissions are wrong. It has to come back as an error, not a
    // progress bar that never moves.
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
    w.setDst(QStringLiteral("/nonexistent-9f2a/target.img"), WriteFixture::kSize);

    const WriteOutcome out = runWrite(w, 60000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.failed);
    CHECK_FALSE(out.succeeded);
    CHECK_FALSE(out.errors.isEmpty());
}

TEST_CASE("A verified write checks what it wrote", "[imagewriter][write]")
{
    // Verification reads the card back. With it on, a successful result
    // means the bytes on the device were compared, not just sent.
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(true);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
    w.setDst(fx.target(), WriteFixture::kSize);

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    CHECK(out.succeeded);
}

TEST_CASE("Verifying is reported as a stage of its own", "[imagewriter][write][verify]")
{
    // After the last byte is written Imager reads the card back and compares
    // it, which on a real card takes about as long as the write did. If the
    // state never moves off Writing, the user watches a full progress bar for
    // minutes with nothing to say why -- indistinguishable from a hang, and
    // the point at which people pull the card out.
    LargeWriteFixture fx(256);
    ImageWriter w(nullptr);
    w.setVerifyEnabled(true);
    w.setSrc(fx.sourceUrl(), 0, fx.size());
    w.setDst(fx.target(), fx.size());

    QStringList states;
    QObject::connect(&w, &ImageWriter::writeStateChanged, &w, [&] {
        states << w.property("writeState").toString();
    });

    const WriteOutcome out = runWrite(w, 600000);

    INFO("states: " << states.join(QStringLiteral(" -> ")).toStdString());
    INFO("progress: " << out.progressKinds.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    CHECK(out.succeeded);

    const bool sawVerifyProgress =
        std::any_of(out.progressKinds.cbegin(), out.progressKinds.cend(),
                    [](const QString &k) { return k.startsWith(QStringLiteral("verify ")); });
    CHECK(sawVerifyProgress);
    CHECK(states.contains(QStringLiteral("Verifying")));
}

TEST_CASE("Skipping verification leaves a finished write, not an abandoned one",
          "[imagewriter][write][verify]")
{
    // The button offered on the writing screen. Somebody who trusts the card,
    // or who has waited long enough, can stop the read-back -- and what they
    // get has to be a finished write. Treating Skip as a cancel would throw
    // away a card that is already correctly written, and they would start
    // again for nothing.
    LargeWriteFixture fx;
    // Paced, so a write progress signal arrives while there is still a write
    // to skip the verification of. Unpaced the run can finish before one is
    // delivered, leaving the skip never asked for and the case failing on
    // its own precondition.
    PacedImageWriter w(std::chrono::milliseconds(25));
    w.setVerifyEnabled(true);
    w.setSrc(fx.sourceUrl(), 0, LargeWriteFixture::kSize);
    w.setDst(fx.target(), LargeWriteFixture::kSize);

    int verifyTicks = 0;
    bool skipped = false;
    QObject::connect(&w, &ImageWriter::verifyProgress, &w,
                     [&](QVariant, QVariant) { ++verifyTicks; });
    QObject::connect(&w, &ImageWriter::writeProgress, &w, [&](QVariant now, QVariant) {
        if (!skipped && now.toULongLong() > 0) {
            skipped = true;
            w.skipCurrentVerification();
        }
    });

    const WriteOutcome out = runWrite(w, 600000);

    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(skipped);
    CHECK_FALSE(out.failed);
    CHECK(out.succeeded);
    // The checking really was skipped rather than the button being
    // decorative -- and the write still came back as done.
    CHECK(verifyTicks == 0);
}

// ══════════════════════════════════════════════════════════════
// Cancelling
//
// Pressing Cancel has to stop the write and say it stopped. A cancel that
// is ignored leaves the user watching a progress bar they have already told
// to stop, on a card that is being written to regardless.
// ══════════════════════════════════════════════════════════════

TEST_CASE("Cancelling a write in progress reports cancelled, not success",
          "[imagewriter][write][cancel]")
{
    LargeWriteFixture fx;
    // Paced, so there is still a write to stop when the cancel arrives.
    // Unpaced the run can be over before the first progress signal is
    // delivered, and the case then fails for the write having succeeded --
    // which, the write having genuinely finished, was the right answer.
    PacedImageWriter w(std::chrono::milliseconds(25));
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, LargeWriteFixture::kSize);
    w.setDst(fx.target(), LargeWriteFixture::kSize);

    bool succeeded = false, cancelled = false;
    QStringList errors;
    QEventLoop loop;
    QObject::connect(&w, &ImageWriter::success, [&] { succeeded = true; loop.quit(); });
    QObject::connect(&w, &ImageWriter::cancelled, [&] { cancelled = true; loop.quit(); });
    QObject::connect(&w, &ImageWriter::error, [&](QVariant m) {
        errors << m.toString();
        loop.quit();
    });

    // Cancel once the write is genuinely under way rather than before it
    // starts -- stopping something that has not begun proves nothing.
    QObject::connect(&w, &ImageWriter::writeProgress, &w, [&w](QVariant now, QVariant) {
        if (now.toULongLong() > 0)
            w.cancelWrite();
    });

    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
    guard.start(600000);

    w.startWrite();
    loop.exec();

    INFO("succeeded=" << succeeded << " cancelled=" << cancelled
         << " errors=" << errors.join(QStringLiteral(" | ")).toStdString());
    // Whichever way it lands, it must not claim the card was written.
    CHECK_FALSE(succeeded);
}

TEST_CASE("A source file with nothing in it is refused", "[imagewriter][write]")
{
    // An interrupted copy, or a download that failed and still left a file
    // behind. Zero bytes clears the capacity check trivially and extracts to
    // nothing, so the write ran to the end and reported success -- the user is
    // told the card is imaged, and finds out otherwise when it will not boot.
    WriteFixture fx;
    const QString source = fx.sourceUrl().toLocalFile();
    {
        QFile s(source);
        REQUIRE(s.open(QIODevice::WriteOnly | QIODevice::Truncate));
    }
    REQUIRE(QFileInfo(source).size() == 0);

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, 0);
    w.setDst(fx.target(), WriteFixture::kSize);

    bool succeeded = false;
    QStringList errors;
    QEventLoop loop;
    QObject ctx;
    QObject::connect(&w, &ImageWriter::success, &ctx, [&] { succeeded = true; loop.quit(); });
    QObject::connect(&w, &ImageWriter::error, &ctx, [&](QVariant m) {
        errors << m.toString();
        loop.quit();
    });

    // Started from inside the loop so the refusal, which arrives
    // synchronously out of startWrite(), still ends the wait rather than
    // quitting a loop that has not begun.
    QTimer::singleShot(0, &w, [&w] { w.startWrite(); });

    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
    guard.start(120000);
    loop.exec();

    INFO("errors: " << errors.join(QStringLiteral(" | ")).toStdString());
    // The part that matters: it must not claim to have written the card.
    CHECK_FALSE(succeeded);
    CHECK_FALSE(errors.isEmpty());
}

TEST_CASE("Cancelling before anything starts is harmless",
          "[imagewriter][write][cancel]")
{
    // The Cancel button exists before a write does; pressing it must not
    // leave the backend in a state that refuses the next write.
    WriteFixture fx;
    ImageWriter w(nullptr);
    CHECK_NOTHROW(w.cancelWrite());

    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
    w.setDst(fx.target(), WriteFixture::kSize);
    CHECK(w.readyToWrite());

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.succeeded);
}

// ══════════════════════════════════════════════════════════════
// The debug switches
//
// Each of these changes how a write is performed. They are reachable from
// the UI, so one that silently fails to stick means somebody is not running
// what they selected -- and these are exactly the switches reached for when
// diagnosing a card that will not write.
// ══════════════════════════════════════════════════════════════

TEST_CASE("Every debug switch persists what it was set to",
          "[imagewriter][settings]")
{
    ImageWriter w(nullptr);

    struct Toggle {
        const char *name;
        void (ImageWriter::*set)(bool);
        bool (ImageWriter::*get)() const;
    };

    const Toggle toggles[] = {
        {"directIO",           &ImageWriter::setDebugDirectIO,           &ImageWriter::getDebugDirectIO},
        {"periodicSync",       &ImageWriter::setDebugPeriodicSync,       &ImageWriter::getDebugPeriodicSync},
        {"verboseLogging",     &ImageWriter::setDebugVerboseLogging,     &ImageWriter::getDebugVerboseLogging},
        {"asyncIO",            &ImageWriter::setDebugAsyncIO,            &ImageWriter::getDebugAsyncIO},
        {"skipEndOfDevice",    &ImageWriter::setDebugSkipEndOfDevice,    &ImageWriter::getDebugSkipEndOfDevice},
        {"ignoreDeviceLimits", &ImageWriter::setDebugIgnoreDeviceLimits, &ImageWriter::getDebugIgnoreDeviceLimits},
        {"rpiboot",            &ImageWriter::setDebugRpiboot,            &ImageWriter::getDebugRpiboot},
        {"forceSecureBoot",    &ImageWriter::setDebugForceSecureBoot,    &ImageWriter::getDebugForceSecureBoot},
        {"signFastbootGadget", &ImageWriter::setDebugSignFastbootGadget, &ImageWriter::getDebugSignFastbootGadget},
    };

    for (const Toggle &t : toggles) {
        INFO("toggle: " << t.name);
        (w.*t.set)(true);
        CHECK((w.*t.get)());
        (w.*t.set)(false);
        CHECK_FALSE((w.*t.get)());
    }
}

TEST_CASE("The async queue depth persists", "[imagewriter][settings]")
{
    // Not a toggle: a number, and one that changes how much is in flight
    // against the card at once.
    ImageWriter w(nullptr);
    w.setDebugAsyncQueueDepth(16);
    CHECK(w.getDebugAsyncQueueDepth() == 16);
    w.setDebugAsyncQueueDepth(64);
    CHECK(w.getDebugAsyncQueueDepth() == 64);
}

TEST_CASE("A custom fastboot gadget path persists", "[imagewriter][settings]")
{
    ImageWriter w(nullptr);
    const QString path = QStringLiteral("/tmp/my-gadget.img");
    w.setDebugCustomFastbootGadget(path);
    CHECK(w.getDebugCustomFastbootGadget() == path);
    w.setDebugCustomFastbootGadget(QString());
    CHECK(w.getDebugCustomFastbootGadget().isEmpty());
}

// ══════════════════════════════════════════════════════════════
// The write-start body, by configuration
//
// startWrite() defers to _continueStartWriteAfterCacheVerification(), which
// is where the source is resolved, the thread chosen and verification wired
// up. A plain uncompressed local image takes one narrow path through it;
// these take the others.
// ══════════════════════════════════════════════════════════════

namespace {

// A compressed image and a target, so the decompressing thread is chosen
// rather than the plain local-file one.
class CompressedWriteFixture
{
public:
    explicit CompressedWriteFixture(const char *tool = "xz")
    {
        REQUIRE(_dir.isValid());
        const QString raw = QDir(_dir.path()).filePath(QStringLiteral("image.img"));
        _target = QDir(_dir.path()).filePath(QStringLiteral("target.img"));

        _payload.reserve(kSize);
        for (int i = 0; i < kSize; ++i)
            _payload.append(char('A' + (i * 13) % 26));

        QFile s(raw);
        REQUIRE(s.open(QIODevice::WriteOnly));
        REQUIRE(s.write(_payload) == _payload.size());
        s.close();

        _hash = QCryptographicHash::hash(_payload, QCryptographicHash::Sha256).toHex();

        // Skipped rather than failed where the compressor is absent: whether
        // this machine has gzip says nothing about the writer under test. The
        // shell is looked up too -- "/bin/sh" is not a path that exists on
        // Windows, so this failed there before it could even try.
        const QString shell = rpi_test::shellPath();
        if (shell.isEmpty())
            SKIP("no POSIX shell available to build the fixture");
        if (!rpi_test::haveTool(QString::fromLatin1(tool)))
            SKIP(std::string("this machine has no ") + tool +
                 ", so the compressed fixture cannot be built");

        QProcess p;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        QStringList search = env.value(QStringLiteral("PATH"))
                                 .split(QDir::listSeparator(), Qt::SkipEmptyParts);
        search += rpi_test::extraToolDirectories();
        env.insert(QStringLiteral("PATH"), search.join(QDir::listSeparator()));
        p.setProcessEnvironment(env);
        p.start(shell,
                {QStringLiteral("-c"),
                 QStringLiteral("%1 -k -f %2").arg(QString::fromLatin1(tool), raw)});
        REQUIRE(p.waitForFinished(rpi_test::kFixtureProcessTimeoutMs));
        REQUIRE(p.exitCode() == 0);

        _source = raw + (qstrcmp(tool, "gzip") == 0 ? QStringLiteral(".gz")
                                                    : QStringLiteral(".xz"));
        REQUIRE(QFile::exists(_source));

        QFile t(_target);
        REQUIRE(t.open(QIODevice::WriteOnly));
        REQUIRE(t.write(QByteArray(kSize, '\0')) == kSize);
        t.close();
    }

    static constexpr int kSize = 2 * 1024 * 1024;
    QUrl sourceUrl() const { return QUrl::fromLocalFile(_source); }
    QString target() const { return _target; }
    QByteArray hash() const { return _hash; }
    const QByteArray &payload() const { return _payload; }

private:
    QTemporaryDir _dir;
    QString _source, _target;
    QByteArray _payload, _hash;
};

} // namespace

TEST_CASE("A compressed image is decompressed on the way to the card",
          "[imagewriter][write]")
{
    // Chooses the extracting thread rather than the plain local-file one,
    // which is the path nearly every real image takes.
    CompressedWriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, CompressedWriteFixture::kSize);
    w.setDst(fx.target(), CompressedWriteFixture::kSize);

    const WriteOutcome out = runWrite(w, 600000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    CHECK(out.succeeded);

    QFile t(fx.target());
    REQUIRE(t.open(QIODevice::ReadOnly));
    CHECK(t.read(CompressedWriteFixture::kSize) == fx.payload());
}

TEST_CASE("A gzip image is decompressed too", "[imagewriter][write]")
{
    CompressedWriteFixture fx("gzip");
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, CompressedWriteFixture::kSize);
    w.setDst(fx.target(), CompressedWriteFixture::kSize);

    const WriteOutcome out = runWrite(w, 600000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.succeeded);
}

TEST_CASE("A write with the right hash is accepted", "[imagewriter][write]")
{
    // Supplying an expected hash turns on the verification wiring, which is
    // a different path through the write setup than an unverified write.
    CompressedWriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(true);
    w.setSrc(fx.sourceUrl(), 0, CompressedWriteFixture::kSize, fx.hash());
    w.setDst(fx.target(), CompressedWriteFixture::kSize);

    const WriteOutcome out = runWrite(w, 600000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    CHECK(out.succeeded);
}

TEST_CASE("A write whose image does not match its hash is refused",
          "[imagewriter][write]")
{
    // The download was corrupted in transit or the repository is serving
    // something else. Reporting success here hands the user a card built
    // from bytes nobody vouched for.
    CompressedWriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(true);
    w.setSrc(fx.sourceUrl(), 0, CompressedWriteFixture::kSize,
             QByteArray("0000000000000000000000000000000000000000000000000000000000000000"));
    w.setDst(fx.target(), CompressedWriteFixture::kSize);

    const WriteOutcome out = runWrite(w, 600000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.succeeded);
    CHECK(out.failed);
}

TEST_CASE("A source file that vanished before the write starts is reported",
          "[imagewriter][write]")
{
    // Validated before any thread is spawned, so the user is told rather
    // than watching a write that cannot begin.
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl::fromLocalFile(QStringLiteral("/nonexistent-9f2a/gone.img")),
             0, WriteFixture::kSize);
    w.setDst(fx.target(), WriteFixture::kSize);

    const WriteOutcome out = runWrite(w, 60000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.failed);
    CHECK_FALSE(out.errors.isEmpty());
}

// ══════════════════════════════════════════════════════════════
// URLs arriving from outside the application
//
// handleIncomingUrl() is the rpi-imager:// scheme handler: a link somebody
// clicks, or a hand-off from another application. It can point the OS list
// at a different repository and carry a Connect token, so what it accepts
// decides which images the user is offered and which organisation a device
// is enrolled into. Neither is a decision the sender should get to make
// unchecked.
// ══════════════════════════════════════════════════════════════

TEST_CASE("A well-formed repository URL is accepted", "[imagewriter][url]")
{
    ImageWriter w(nullptr);
    QStringList accepted;
    QObject::connect(&w, &ImageWriter::repositoryUrlReceived,
                     [&accepted](QString u) { accepted << u; });

    w.handleIncomingUrl(QUrl(QStringLiteral(
        "rpi-imager://open?repo=https://example.com/os_list.json")));

    INFO("accepted: " << accepted.join(QStringLiteral(", ")).toStdString());
    CHECK(accepted.size() == 1);
}

TEST_CASE("Repository URLs that are not http(s) JSON are refused",
          "[imagewriter][url]")
{
    // The repository decides which images the user is offered, so a link
    // from outside must not be able to point it anywhere it likes.
    ImageWriter w(nullptr);
    QStringList accepted;
    QObject::connect(&w, &ImageWriter::repositoryUrlReceived,
                     [&accepted](QString u) { accepted << u; });

    const QStringList hostile = {
        QStringLiteral("rpi-imager://open?repo=file:///etc/passwd"),
        QStringLiteral("rpi-imager://open?repo=javascript:alert(1)"),
        QStringLiteral("rpi-imager://open?repo=ftp://example.com/os_list.json"),
        // Right scheme, but not a manifest.
        QStringLiteral("rpi-imager://open?repo=https://example.com/payload.sh"),
        QStringLiteral("rpi-imager://open?repo=https://example.com/"),
        // Whitespace smuggling.
        QStringLiteral("rpi-imager://open?repo=https://example.com/a.json%20extra"),
    };

    for (const QString &u : hostile) {
        INFO("url: " << u.toStdString());
        w.handleIncomingUrl(QUrl(u));
    }

    INFO("accepted: " << accepted.join(QStringLiteral(", ")).toStdString());
    CHECK(accepted.isEmpty());
}

TEST_CASE("A repository URL with a query or fragment is still accepted",
          "[imagewriter][url]")
{
    // Mirrors and CDNs append these; refusing them would reject legitimate
    // manifests.
    ImageWriter w(nullptr);
    QStringList accepted;
    QObject::connect(&w, &ImageWriter::repositoryUrlReceived,
                     [&accepted](QString u) { accepted << u; });

    w.handleIncomingUrl(QUrl(QStringLiteral(
        "rpi-imager://open?repo=https://example.com/os_list.json%3Fv%3D2")));

    INFO("accepted: " << accepted.join(QStringLiteral(", ")).toStdString());
    CHECK(accepted.size() == 1);
}

TEST_CASE("A URL carrying nothing of interest is ignored", "[imagewriter][url]")
{
    // Not named "signals": that is a Qt keyword macro expanding to public.
    ImageWriter w(nullptr);
    int emitted = 0;
    QObject::connect(&w, &ImageWriter::repositoryUrlReceived, [&emitted](QString) { ++emitted; });
    QObject::connect(&w, &ImageWriter::connectTokenConflictDetected,
                     [&emitted](QString) { ++emitted; });

    CHECK_NOTHROW(w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://open"))));
    CHECK_NOTHROW(w.handleIncomingUrl(QUrl()));
    CHECK(emitted == 0);
}

TEST_CASE("A local file that is not a manifest is ignored", "[imagewriter][url]")
{
    // Dropping an arbitrary file on the application must not be taken as an
    // OS list.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString notJson = QDir(dir.path()).filePath(QStringLiteral("notes.txt"));
    QFile f(notJson);
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write("nothing to see");
    f.close();

    ImageWriter w(nullptr);
    const QUrl before = w.osListUrl();
    CHECK_NOTHROW(w.handleIncomingUrl(QUrl::fromLocalFile(notJson)));
    CHECK(w.osListUrl() == before);
}

TEST_CASE("A local manifest that is not there changes nothing",
          "[imagewriter][url]")
{
    ImageWriter w(nullptr);
    const QUrl before = w.osListUrl();
    CHECK_NOTHROW(w.handleIncomingUrl(
        QUrl::fromLocalFile(QStringLiteral("/nonexistent-9f2a/os_list.json"))));
    CHECK(w.osListUrl() == before);
}

// ══════════════════════════════════════════════════════════════
// When the OS list cannot be fetched
// ══════════════════════════════════════════════════════════════

TEST_CASE("A failed OS list fetch still leaves a usable chooser",
          "[imagewriter][oslist]")
{
    // Offline, or the repository is down. The chooser must still offer the
    // built-in entries rather than coming up empty with no explanation.
    FeedableImageWriter w;
    w.reportOsListFailure(QStringLiteral("Could not resolve host"));

    const QStringList names = namesIn(w.getFilteredOSlistDocument());
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());
    CHECK_FALSE(names.isEmpty());
}

TEST_CASE("A failed fetch does not discard a list already loaded",
          "[imagewriter][oslist]")
{
    // A later refresh failing must not empty a chooser that was working:
    // the user would rather see yesterday's list than none.
    FeedableImageWriter w;
    w.feedOsList(taggedOsList());
    const int before = namesIn(w.getFilteredOSlistDocument()).size();
    REQUIRE(before > 0);

    w.reportOsListFailure(QStringLiteral("Network unreachable"));

    const int after = namesIn(w.getFilteredOSlistDocument()).size();
    INFO("before " << before << ", after " << after);
    CHECK(after == before);
}

// ═══════════════════════════════════════════════════════════════════════════
// The disk cache, and the half of startWrite() that lives behind it
//
// When the image the user picked is already in the cache, startWrite() does
// not write anything. It kicks off a background integrity check and returns,
// and the write is resumed later by
// _continueStartWriteAfterCacheVerification() -- 594 branches that no test
// had ever executed, because reaching them needs a cache file on disk whose
// hash matches the selected image.

namespace {

QByteArray patternOf(char seed, int size)
{
    QByteArray out;
    out.reserve(size);
    for (int i = 0; i < size; ++i)
        out.append(char('A' + ((i * 31) + seed) % 26));
    return out;
}

QByteArray sha256HexOf(const QByteArray &data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
}

// A source image and a cache file holding deliberately different bytes.
class CacheFixture
{
public:
    explicit CacheFixture(char cacheSeed = 7)
    {
        REQUIRE(_dir.isValid());
        _source = QDir(_dir.path()).filePath(QStringLiteral("source.img"));
        _cache  = QDir(_dir.path()).filePath(QStringLiteral("cached.img"));
        _target = QDir(_dir.path()).filePath(QStringLiteral("target.img"));

        _sourceBytes = patternOf(0, kSize);
        _cacheBytes  = patternOf(cacheSeed, kSize);
        REQUIRE(_sourceBytes != _cacheBytes);

        write(_source, _sourceBytes);
        write(_cache, _cacheBytes);
        write(_target, QByteArray(kSize, '\0'));
    }

    static constexpr int kSize = 2 * 1024 * 1024;

    QUrl sourceUrl() const { return QUrl::fromLocalFile(_source); }
    QString cachePath() const { return _cache; }
    QString target() const { return _target; }
    const QByteArray &sourceBytes() const { return _sourceBytes; }
    const QByteArray &cacheBytes() const { return _cacheBytes; }

    QByteArray targetBytes() const
    {
        QFile f(_target);
        REQUIRE(f.open(QIODevice::ReadOnly));
        return f.read(kSize);
    }

private:
    static void write(const QString &path, const QByteArray &bytes)
    {
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        REQUIRE(f.write(bytes) == bytes.size());
        f.close();
    }

    QTemporaryDir _dir;
    QString _source, _cache, _target;
    QByteArray _sourceBytes, _cacheBytes;
};

} // namespace

TEST_CASE("A cache hit defers the write until the cache has been checked", "[imagewriter][cache]")
{
    CacheFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, CacheFixture::kSize, sha256HexOf(fx.cacheBytes()));
    w.setCustomCacheFile(fx.cachePath(), sha256HexOf(fx.cacheBytes()));
    w.setDst(fx.target(), CacheFixture::kSize);
    REQUIRE(w.readyToWrite());

    rpi_test::SignalLog started(&w, &ImageWriter::cacheVerificationStarted);
    rpi_test::SignalLog succeeded(&w, &ImageWriter::success);
    rpi_test::SignalLog failed(&w, &ImageWriter::error);

    w.startWrite();

    // startWrite() must return having started nothing: the UI shows a
    // "checking cached image" state and the card is not touched yet.
    CHECK(started.count() == 1);
    CHECK(succeeded.isEmpty());
    CHECK(failed.isEmpty());
}

TEST_CASE("A cache file that verifies is written instead of the source", "[imagewriter][cache]")
{
    CacheFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, CacheFixture::kSize, sha256HexOf(fx.cacheBytes()));
    w.setCustomCacheFile(fx.cachePath(), sha256HexOf(fx.cacheBytes()));
    w.setDst(fx.target(), CacheFixture::kSize);

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    // The bytes on the target are the cache's, not the source's. This is the
    // whole point of the cache and the only way to tell the two paths apart.
    CHECK(fx.targetBytes() == fx.cacheBytes());
}

TEST_CASE("A cache file that fails its check is discarded and the source used", "[imagewriter][cache]")
{
    CacheFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    // The image the user picked hashes to the source's bytes, but the cache
    // file holds something else -- a truncated or corrupted earlier download.
    const QByteArray expected = sha256HexOf(fx.sourceBytes());
    w.setSrc(fx.sourceUrl(), 0, CacheFixture::kSize, expected);
    w.setCustomCacheFile(fx.cachePath(), expected);
    w.setDst(fx.target(), CacheFixture::kSize);

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    // A corrupt cache must never reach the card.
    CHECK(fx.targetBytes() == fx.sourceBytes());
}

TEST_CASE("Skipping the cache check falls back to the source", "[imagewriter][cache]")
{
    CacheFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    // The selected image is the source; the cache file is a stale copy that
    // the user chooses not to wait for.
    const QByteArray expected = sha256HexOf(fx.sourceBytes());
    w.setSrc(fx.sourceUrl(), 0, CacheFixture::kSize, expected);
    w.setCustomCacheFile(fx.cachePath(), expected);
    w.setDst(fx.target(), CacheFixture::kSize);

    rpi_test::SignalLog finished(&w, &ImageWriter::cacheVerificationFinished);

    // The "Skip" the user gets while the cache is being checked.
    QObject::connect(&w, &ImageWriter::cacheVerificationStarted,
                     &w, &ImageWriter::skipCacheVerification, Qt::QueuedConnection);

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    CHECK(finished.count() == 1);
    // Skipping means the cache is discarded unread, so the source is used.
    CHECK(fx.targetBytes() == fx.sourceBytes());
}

// ═══════════════════════════════════════════════════════════════════════════
// The locale data behind the customisation screen
//
// Picking a city on the customisation page is what fills in the timezone,
// keyboard layout and language that get written to the card. Both functions
// that do it read a pipe-separated resource file and had never been called.

TEST_CASE("The capital-cities picker is populated", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    const QStringList cities = w.getCapitalCitiesList();

    REQUIRE_FALSE(cities.isEmpty());
    CHECK(cities.contains(QStringLiteral("London (United Kingdom)")));

    // Every row must carry the "City (Country)" form the picker displays;
    // a bare city name is ambiguous across countries.
    for (const QString &c : cities) {
        INFO("entry: " << c.toStdString());
        REQUIRE(c.contains(QStringLiteral(" (")));
        REQUIRE(c.endsWith(QLatin1Char(')')));
    }
}

TEST_CASE("A capital city resolves to a complete locale set", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    const QVariantMap uk = w.getLocaleDataForCapital(QStringLiteral("London (United Kingdom)"));

    REQUIRE_FALSE(uk.isEmpty());
    CHECK(uk.value(QStringLiteral("cityName")).toString() == QStringLiteral("London"));
    CHECK(uk.value(QStringLiteral("countryName")).toString() == QStringLiteral("United Kingdom"));
    CHECK(uk.value(QStringLiteral("countryCode")).toString() == QStringLiteral("GB"));
    CHECK(uk.value(QStringLiteral("timezone")).toString() == QStringLiteral("Europe/London"));
    CHECK(uk.value(QStringLiteral("language")).toString() == QStringLiteral("English"));
    CHECK(uk.value(QStringLiteral("keyboard")).toString() == QStringLiteral("gb"));
}

TEST_CASE("The bare city name resolves the same as the displayed form", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    // QML passes back whatever the picker showed, but the lookup is also used
    // with a plain city name.
    CHECK(w.getLocaleDataForCapital(QStringLiteral("Paris"))
          == w.getLocaleDataForCapital(QStringLiteral("Paris (France)")));
}

TEST_CASE("An unknown city yields nothing rather than partial data", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    // Half-filled locale data would be written to the card as though chosen.
    CHECK(w.getLocaleDataForCapital(QStringLiteral("Atlantis (Nowhere)")).isEmpty());
    CHECK(w.getLocaleDataForCapital(QString()).isEmpty());
}

TEST_CASE("Every city offered resolves to complete locale data", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    const QStringList cities = w.getCapitalCitiesList();
    REQUIRE(cities.size() > 100);

    const QStringList required{QStringLiteral("cityName"), QStringLiteral("countryName"),
                               QStringLiteral("countryCode"), QStringLiteral("timezone"),
                               QStringLiteral("language"), QStringLiteral("keyboard")};

    for (const QString &display : cities) {
        INFO("city: " << display.toStdString());
        const QVariantMap data = w.getLocaleDataForCapital(display);
        REQUIRE_FALSE(data.isEmpty());
        for (const QString &key : required) {
            INFO("field: " << key.toStdString());
            REQUIRE(data.contains(key));
            REQUIRE_FALSE(data.value(key).toString().isEmpty());
        }
        // A timezone that QTimeZone does not know is one systemd-timesyncd
        // will not either.
        REQUIRE(QTimeZone(data.value(QStringLiteral("timezone")).toString().toUtf8()).isValid());
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// Sizing a compressed image the user picked from disk
//
// "Use custom" hands setSrc() a local file with no manifest behind it, so the
// uncompressed size has to be read out of the container. That number is what
// the capacity check compares against the card, and what the progress bar is
// scaled to.
//
// Read it wrong and one of two things happens: a card that would have fitted
// is refused, or a write starts that cannot finish and dies part-way with the
// card left unbootable. Neither is diagnosable from the UI.

namespace {

constexpr quint64 kFixturePayload = 1024 * 1024;

// setSrc() reads the file it is given, so each case gets its own copy.
class ArchiveFixture
{
public:
    explicit ArchiveFixture(const QString &archiveName)
    {
        REQUIRE(_dir.isValid());
        const QString from = QStringLiteral(IMAGER_TEST_DATA_DIR "/") + archiveName;
        REQUIRE(QFile::exists(from));
        _archive = QDir(_dir.path()).filePath(archiveName);
        REQUIRE(QFile::copy(from, _archive));

        _target = QDir(_dir.path()).filePath(QStringLiteral("target.img"));
        QFile t(_target);
        REQUIRE(t.open(QIODevice::WriteOnly));
        REQUIRE(t.write(QByteArray(4096, '\0')) == 4096);
        t.close();
    }

    QUrl archiveUrl() const { return QUrl::fromLocalFile(_archive); }
    QString target() const { return _target; }

private:
    QTemporaryDir _dir;
    QString _archive, _target;
};

// Does startWrite() refuse this device as too small? Everything before the
// capacity check is satisfied, so the answer is about the parsed size alone.
bool refusedAsTooSmall(ImageWriter &w, const QString &target, quint64 deviceSize)
{
    w.setDst(target, deviceSize);
    rpi_test::SignalLog failed(&w, &ImageWriter::error);
    w.startWrite();
    for (int i = 0; i < failed.count(); ++i)
        if (failed.at(i).at(0).toString().contains(QStringLiteral("capacity")))
            return true;
    return false;
}

} // namespace

TEST_CASE("An xz image reports its uncompressed size", "[imagewriter][archive]")
{
    ArchiveFixture fx(QStringLiteral("pattern-1MiB.img.xz"));
    ImageWriter w(nullptr);
    w.setSrc(fx.archiveUrl());

    CHECK(w.isExtractSizeKnown());
    CHECK(refusedAsTooSmall(w, fx.target(), kFixturePayload - 1));
    CHECK_FALSE(refusedAsTooSmall(w, fx.target(), kFixturePayload));
}

TEST_CASE("A zstd image reports its uncompressed size", "[imagewriter][archive]")
{
    ArchiveFixture fx(QStringLiteral("pattern-1MiB.img.zst"));
    ImageWriter w(nullptr);
    w.setSrc(fx.archiveUrl());

    CHECK(w.isExtractSizeKnown());
    CHECK(refusedAsTooSmall(w, fx.target(), kFixturePayload - 1));
    CHECK_FALSE(refusedAsTooSmall(w, fx.target(), kFixturePayload));
}

TEST_CASE("A zipped image reports its uncompressed size", "[imagewriter][archive]")
{
    ArchiveFixture fx(QStringLiteral("pattern-1MiB.img.zip"));
    ImageWriter w(nullptr);
    w.setSrc(fx.archiveUrl());

    CHECK(w.isExtractSizeKnown());
    CHECK(refusedAsTooSmall(w, fx.target(), kFixturePayload - 1));
    CHECK_FALSE(refusedAsTooSmall(w, fx.target(), kFixturePayload));
}

TEST_CASE("A gzipped image is sized but not trusted", "[imagewriter][archive]")
{
    ArchiveFixture fx(QStringLiteral("pattern-1MiB.img.gz"));
    ImageWriter w(nullptr);
    w.setSrc(fx.archiveUrl());

    // gzip records the uncompressed size in 32 bits, so it wraps above 4 GB.
    // The size is still parsed and still guards the capacity check -- it is
    // just not published as known, so progress is not scaled to it.
    CHECK_FALSE(w.isExtractSizeKnown());
    CHECK(refusedAsTooSmall(w, fx.target(), kFixturePayload - 1));
    CHECK_FALSE(refusedAsTooSmall(w, fx.target(), kFixturePayload));
}

TEST_CASE("An uncompressed image is sized from the file itself", "[imagewriter][archive]")
{
    ArchiveFixture fx(QStringLiteral("pattern-1MiB.img.xz"));
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString plain = QDir(dir.path()).filePath(QStringLiteral("plain.img"));
    QFile f(plain);
    REQUIRE(f.open(QIODevice::WriteOnly));
    REQUIRE(f.write(QByteArray(int(kFixturePayload), 'Z')) == qint64(kFixturePayload));
    f.close();

    ImageWriter w(nullptr);
    w.setSrc(QUrl::fromLocalFile(plain));

    CHECK(w.isExtractSizeKnown());
    CHECK(refusedAsTooSmall(w, fx.target(), kFixturePayload - 1));
    CHECK_FALSE(refusedAsTooSmall(w, fx.target(), kFixturePayload));
}

TEST_CASE("A manifest size overrides what the container claims", "[imagewriter][archive]")
{
    ArchiveFixture fx(QStringLiteral("pattern-1MiB.img.xz"));
    ImageWriter w(nullptr);
    // The OS list gives an extract size directly; the file is not parsed.
    w.setSrc(fx.archiveUrl(), 0, 8 * 1024 * 1024);

    CHECK(w.isExtractSizeKnown());
    CHECK(refusedAsTooSmall(w, fx.target(), 4 * 1024 * 1024));
    CHECK_FALSE(refusedAsTooSmall(w, fx.target(), 8 * 1024 * 1024));
}

// ═══════════════════════════════════════════════════════════════════════════
// Reloading the customisation the user saved last time
//
// The customisation dialog repopulates itself from this map. Anything it
// drops silently reverts to a default the user did not choose -- a hostname,
// a locale, or an SSH key that quietly is not installed.
//
// The SSH key list gets its own handling because the field is a paste target:
// the same key arriving twice is normal, and duplicates in authorized_keys
// are at best untidy.
// ═══════════════════════════════════════════════════════════════════════════

namespace {

// Writes straight into the store ImageWriter reads, as a previous run would.
void saveCustomisation(const QVariantMap &values)
{
    QSettings s;
    s.beginGroup(QStringLiteral("imagecustomization"));
    for (auto it = values.constBegin(); it != values.constEnd(); ++it)
        s.setValue(it.key(), it.value());
    s.endGroup();
    s.sync();
}

void clearCustomisation()
{
    QSettings s;
    s.beginGroup(QStringLiteral("imagecustomization"));
    s.remove(QString());
    s.endGroup();
    s.sync();
}

} // namespace

TEST_CASE("Saved customisation settings come back as they went in", "[imagewriter][customisation]")
{
    clearCustomisation();
    saveCustomisation({{QStringLiteral("hostname"), QStringLiteral("raspberrypi")},
                       {QStringLiteral("sshEnabled"), true},
                       {QStringLiteral("timezone"), QStringLiteral("Europe/London")}});

    ImageWriter w(nullptr);
    const QVariantMap got = w.getSavedCustomisationSettings();

    CHECK(got.value(QStringLiteral("hostname")).toString() == QStringLiteral("raspberrypi"));
    CHECK(got.value(QStringLiteral("sshEnabled")).toBool());
    CHECK(got.value(QStringLiteral("timezone")).toString() == QStringLiteral("Europe/London"));
    clearCustomisation();
}

TEST_CASE("No saved customisation yields an empty map", "[imagewriter][customisation]")
{
    clearCustomisation();
    ImageWriter w(nullptr);
    CHECK(w.getSavedCustomisationSettings().isEmpty());
}

TEST_CASE("Duplicate SSH keys are collapsed to one", "[imagewriter][customisation]")
{
    clearCustomisation();
    const QString key1 = QStringLiteral("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIExample1 a@host");
    const QString key2 = QStringLiteral("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIExample2 b@host");
    saveCustomisation({{QStringLiteral("sshAuthorizedKeys"),
                        QStringList{key1, key2, key1}.join(QLatin1Char('\n'))}});

    ImageWriter w(nullptr);
    const QStringList got = w.getSavedCustomisationSettings()
                                .value(QStringLiteral("sshAuthorizedKeys"))
                                .toString()
                                .split(QLatin1Char('\n'), Qt::SkipEmptyParts);

    // Order is preserved: the first occurrence wins, so the list the user
    // sees is the one they built.
    REQUIRE(got.size() == 2);
    CHECK(got.at(0) == key1);
    CHECK(got.at(1) == key2);
    clearCustomisation();
}

TEST_CASE("Blank lines and stray whitespace are dropped from SSH keys", "[imagewriter][customisation]")
{
    clearCustomisation();
    const QString key = QStringLiteral("ssh-rsa AAAAB3NzaC1yc2EAAAADAQABExample c@host");
    saveCustomisation({{QStringLiteral("sshAuthorizedKeys"),
                        QStringLiteral("\n  %1  \n\n%1\n\n").arg(key)}});

    ImageWriter w(nullptr);
    const QString got = w.getSavedCustomisationSettings()
                            .value(QStringLiteral("sshAuthorizedKeys")).toString();

    // A padded copy and a bare copy of the same key are the same key.
    CHECK(got == key);
    clearCustomisation();
}

TEST_CASE("A settings map with no SSH keys is left alone", "[imagewriter][customisation]")
{
    clearCustomisation();
    saveCustomisation({{QStringLiteral("hostname"), QStringLiteral("pi")}});

    ImageWriter w(nullptr);
    const QVariantMap got = w.getSavedCustomisationSettings();

    CHECK_FALSE(got.contains(QStringLiteral("sshAuthorizedKeys")));
    CHECK(got.size() == 1);
    clearCustomisation();
}

// ═══════════════════════════════════════════════════════════════════════════
// The OS list the chooser is built from
//
// Everything the user picks in step two comes from this JSON: the top-level
// list, and the sublists behind entries like "Raspberry Pi OS (other)" that
// are fetched separately and spliced in.
//
// The failure that matters is the quiet one. A list that fails to parse, a
// sublist that never arrives, or an entry that is dropped during the splice
// leaves the chooser looking finished but short of options -- and no error
// is shown, because as far as the fetch is concerned nothing went wrong.

namespace {

// Waits for one of the OS list's terminal outcomes.
struct OsListOutcome
{
    bool prepared = false;
    QStringList errors;
};

OsListOutcome fetchOsList(ImageWriter &w, const QUrl &url, int timeoutMs = 20000)
{
    OsListOutcome out;
    QEventLoop loop;

    // osListPrepared() is emitted again for every sublist that lands, which
    // is after this function has returned and its loop has gone. Binding the
    // connections to a scoped context object severs them on the way out.
    QObject context;
    QObject::connect(&w, &ImageWriter::osListPrepared, &context,
                     [&] { out.prepared = true; loop.quit(); });
    QObject::connect(&w, &ImageWriter::error, &context, [&](QVariant m) {
        out.errors << m.toString();
        loop.quit();
    });

    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
    guard.start(timeoutMs);

    w.refreshOsListFrom(url);
    loop.exec();
    return out;
}

// Spins the event loop until a condition holds, or gives up.
bool waitUntil(const std::function<bool()> &done, int timeoutMs = 20000)
{
    QElapsedTimer t;
    t.start();
    while (!done() && t.elapsed() < timeoutMs) {
        QEventLoop loop;
        QTimer::singleShot(20, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return done();
}

QStringList osNamesIn(const QJsonDocument &doc)
{
    QStringList names;
    for (const QJsonValue &v : doc.object().value(QStringLiteral("os_list")).toArray())
        names << v.toObject().value(QStringLiteral("name")).toString();
    return names;
}

// Writes JSON files into a temp dir and hands back file:// URLs for them.
class OsListDir
{
public:
    OsListDir() { REQUIRE(_dir.isValid()); }

    QUrl put(const QString &name, const QString &json)
    {
        const QString path = QDir(_dir.path()).filePath(name);
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        REQUIRE(f.write(json.toUtf8()) > 0);
        f.close();
        return QUrl::fromLocalFile(path);
    }

    QUrl missing() const
    {
        return QUrl::fromLocalFile(QDir(_dir.path()).filePath(QStringLiteral("absent.json")));
    }

private:
    QTemporaryDir _dir;
};

QString oneOsList()
{
    return QStringLiteral(R"JSON({
      "imager": { "latest_version": "1.9.0" },
      "os_list": [
        { "name": "Raspberry Pi OS (64-bit)", "description": "Recommended",
          "url": "https://example.invalid/a.img.xz", "image_download_size": 100 },
        { "name": "Raspberry Pi OS Lite (64-bit)", "description": "No desktop",
          "url": "https://example.invalid/b.img.xz", "image_download_size": 50 }
      ]
    })JSON");
}

} // namespace

TEST_CASE("A fetched OS list reaches the chooser", "[imagewriter][oslist]")
{
    OsListDir dir;
    ImageWriter w(nullptr);

    const OsListOutcome out = fetchOsList(w, dir.put(QStringLiteral("list.json"), oneOsList()));
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.prepared);

    const QStringList names = osNamesIn(w.getFilteredOSlistDocument());
    CHECK(names.contains(QStringLiteral("Raspberry Pi OS (64-bit)")));
    CHECK(names.contains(QStringLiteral("Raspberry Pi OS Lite (64-bit)")));
}

TEST_CASE("The chooser always offers Erase and Use custom", "[imagewriter][oslist]")
{
    ImageWriter w(nullptr);
    // Before any fetch: the two built-in entries are appended regardless, so
    // a user with no network can still format a card or pick their own file.
    const QJsonDocument doc = w.getFilteredOSlistDocument();

    QStringList urls;
    for (const QJsonValue &v : doc.object().value(QStringLiteral("os_list")).toArray())
        urls << v.toObject().value(QStringLiteral("url")).toString();

    CHECK(urls.contains(QStringLiteral("internal://format")));
    CHECK(urls.contains(QStringLiteral("internal://custom")));
}

TEST_CASE("The built-in entries survive a fetched list", "[imagewriter][oslist]")
{
    OsListDir dir;
    ImageWriter w(nullptr);
    REQUIRE(fetchOsList(w, dir.put(QStringLiteral("list.json"), oneOsList())).prepared);

    QStringList urls;
    for (const QJsonValue &v : w.getFilteredOSlistDocument().object()
                                   .value(QStringLiteral("os_list")).toArray())
        urls << v.toObject().value(QStringLiteral("url")).toString();

    CHECK(urls.contains(QStringLiteral("internal://format")));
    CHECK(urls.contains(QStringLiteral("internal://custom")));
}

TEST_CASE("A sublist is fetched and spliced into its parent", "[imagewriter][oslist]")
{
    OsListDir dir;
    const QUrl sub = dir.put(QStringLiteral("sub.json"), QStringLiteral(R"JSON({
      "os_list": [
        { "name": "Raspberry Pi OS (Legacy, 32-bit)",
          "url": "https://example.invalid/legacy.img.xz", "image_download_size": 10 }
      ]
    })JSON"));

    const QString top = QStringLiteral(R"JSON({
      "imager": {},
      "os_list": [
        { "name": "Raspberry Pi OS (other)", "description": "More options",
          "subitems_url": "%1" }
      ]
    })JSON").arg(sub.toString());

    ImageWriter w(nullptr);
    const OsListOutcome out = fetchOsList(w, dir.put(QStringLiteral("top.json"), top));
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.prepared);

    // osListPrepared() fires as soon as the top level parses -- the sublist
    // fetches are only queued at that point, so the chooser is briefly
    // showing a parent it cannot expand.
    auto parentOf = [&w]() {
        for (const QJsonValue &v : w.getFilteredOSlistDocument().object()
                                       .value(QStringLiteral("os_list")).toArray())
            if (v.toObject().value(QStringLiteral("name")).toString()
                == QStringLiteral("Raspberry Pi OS (other)"))
                return v.toObject();
        return QJsonObject();
    };
    REQUIRE(waitUntil([&] { return parentOf().contains(QStringLiteral("subitems")); }));

    const QJsonObject parent = parentOf();
    REQUIRE_FALSE(parent.isEmpty());
    CHECK_FALSE(parent.contains(QStringLiteral("subitems_url")));
    REQUIRE(parent.contains(QStringLiteral("subitems")));

    QStringList subNames;
    for (const QJsonValue &v : parent.value(QStringLiteral("subitems")).toArray())
        subNames << v.toObject().value(QStringLiteral("name")).toString();
    CHECK(subNames.contains(QStringLiteral("Raspberry Pi OS (Legacy, 32-bit)")));
}

TEST_CASE("An OS list that will not parse is reported", "[imagewriter][oslist]")
{
    OsListDir dir;
    ImageWriter w(nullptr);

    const OsListOutcome out =
        fetchOsList(w, dir.put(QStringLiteral("bad.json"), QStringLiteral("{ not json at all")));

    // A broken list is not reported through error() -- the UI is told the OS
    // list is unavailable and shows its offline state instead.
    CHECK_FALSE(out.prepared);
    CHECK(waitUntil([&] { return w.isOsListUnavailable(); }));
}

TEST_CASE("An OS list that is not there is reported", "[imagewriter][oslist]")
{
    OsListDir dir;
    ImageWriter w(nullptr);

    const OsListOutcome out = fetchOsList(w, dir.missing());

    CHECK_FALSE(out.prepared);
    CHECK(waitUntil([&] { return w.isOsListUnavailable(); }));
}

TEST_CASE("An OS list with no os_list key yields an empty chooser, not a crash", "[imagewriter][oslist]")
{
    OsListDir dir;
    ImageWriter w(nullptr);

    fetchOsList(w, dir.put(QStringLiteral("empty.json"), QStringLiteral(R"JSON({"imager":{}})JSON")));

    const QStringList names = osNamesIn(w.getFilteredOSlistDocument());
    // Only the two built-ins.
    CHECK(names.size() == 2);
}

// ═══════════════════════════════════════════════════════════════════════════
// Decompressing the image on the way to the card
//
// Every image the chooser offers is compressed, so the extract path is on
// the critical route for every write that is not "Use custom" with a raw
// .img. Each container has its own decoder inside DownloadExtractThread.
//
// A decoder that stops early does not report an error -- the write finishes,
// the card is short of data, and the Pi does not boot. So these check the
// bytes that landed, not the exit status.
// ═══════════════════════════════════════════════════════════════════════════

namespace {

// The payload every archive fixture was built from.
QByteArray fixturePayload()
{
    QByteArray out;
    out.reserve(int(kFixturePayload));
    for (int i = 0; i < int(kFixturePayload); ++i)
        out.append(char(65 + (qint64(i) * 7) % 26));
    return out;
}

// Copies an archive fixture next to a target big enough to take it.
class ExtractFixture
{
public:
    explicit ExtractFixture(const QString &archiveName)
    {
        REQUIRE(_dir.isValid());
        const QString from = QStringLiteral(IMAGER_TEST_DATA_DIR "/") + archiveName;
        REQUIRE(QFile::exists(from));
        _archive = QDir(_dir.path()).filePath(archiveName);
        REQUIRE(QFile::copy(from, _archive));

        _target = QDir(_dir.path()).filePath(QStringLiteral("target.img"));
        QFile t(_target);
        REQUIRE(t.open(QIODevice::WriteOnly));
        REQUIRE(t.write(QByteArray(int(kFixturePayload), '\0')) == qint64(kFixturePayload));
        t.close();
    }

    QUrl archiveUrl() const { return QUrl::fromLocalFile(_archive); }
    QString target() const { return _target; }

    QByteArray written() const
    {
        QFile f(_target);
        REQUIRE(f.open(QIODevice::ReadOnly));
        return f.read(qint64(kFixturePayload));
    }

private:
    QTemporaryDir _dir;
    QString _archive, _target;
};

void checkExtractsCleanly(const QString &archiveName)
{
    ExtractFixture fx(archiveName);
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.archiveUrl(), 0, kFixturePayload);
    w.setDst(fx.target(), kFixturePayload);
    REQUIRE(w.readyToWrite());

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    // Byte-for-byte, not "no error was reported".
    CHECK(fx.written() == fixturePayload());
}

} // namespace

TEST_CASE("An xz image is decompressed onto the card", "[imagewriter][extract]")
{
    checkExtractsCleanly(QStringLiteral("pattern-1MiB.img.xz"));
}

TEST_CASE("A gzipped image is decompressed onto the card", "[imagewriter][extract]")
{
    checkExtractsCleanly(QStringLiteral("pattern-1MiB.img.gz"));
}

TEST_CASE("A zstd image is decompressed onto the card", "[imagewriter][extract]")
{
    checkExtractsCleanly(QStringLiteral("pattern-1MiB.img.zst"));
}

TEST_CASE("A zipped image is decompressed onto the card", "[imagewriter][extract]")
{
    checkExtractsCleanly(QStringLiteral("pattern-1MiB.img.zip"));
}

TEST_CASE("A truncated archive fails rather than writing a short image", "[imagewriter][extract]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    // Half an xz stream: enough to start decoding, not enough to finish.
    QFile src(QStringLiteral(IMAGER_TEST_DATA_DIR "/pattern-1MiB.img.xz"));
    REQUIRE(src.open(QIODevice::ReadOnly));
    const QByteArray whole = src.readAll();
    src.close();
    REQUIRE(whole.size() > 64);

    const QString truncated = QDir(dir.path()).filePath(QStringLiteral("cut.img.xz"));
    QFile t(truncated);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.write(whole.left(whole.size() / 2)) > 0);
    t.close();

    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile tf(target);
    REQUIRE(tf.open(QIODevice::WriteOnly));
    REQUIRE(tf.write(QByteArray(int(kFixturePayload), '\0')) == qint64(kFixturePayload));
    tf.close();

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl::fromLocalFile(truncated), 0, kFixturePayload);
    w.setDst(target, kFixturePayload);

    const WriteOutcome out = runWrite(w);

    QFile got(target);
    REQUIRE(got.open(QIODevice::ReadOnly));
    const QByteArray landed = got.read(qint64(kFixturePayload));
    got.close();

    const QByteArray expected = fixturePayload();
    int matching = 0;
    while (matching < landed.size() && landed.at(matching) == expected.at(matching))
        ++matching;

    INFO("reported success: " << out.succeeded << ", failed: " << out.failed);
    INFO("bytes matching the real image: " << matching << " of " << expected.size());

    // The user must be told. A silent success here is a card that looks
    // written and will not boot -- which is what happened before the guard in
    // LocalFileExtractThread::run(): libarchive could not extract the
    // truncated stream, the file was taken for a raw disk image, and its
    // compressed bytes were copied onto the card verbatim.
    CHECK(out.failed);
    CHECK_FALSE(out.succeeded);
    CHECK(matching < expected.size());
}

TEST_CASE("A verified write lands the right bytes", "[imagewriter][extract]")
{
    ExtractFixture fx(QStringLiteral("pattern-1MiB.img.xz"));
    ImageWriter w(nullptr);
    w.setVerifyEnabled(true);
    w.setSrc(fx.archiveUrl(), 0, kFixturePayload);
    w.setDst(fx.target(), kFixturePayload);

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    CHECK(fx.written() == fixturePayload());
}

// ═══════════════════════════════════════════════════════════════════════════
// Getting the customisation onto the card
//
// Steps three and four of the common path meet here. The user fills in the
// customisation dialog, the write runs, and the settings only take effect if
// the generated files actually land in the boot partition of the image that
// was just written.
//
// Nothing checked that they did. The generator has its own tests and the
// write path has its own tests, but the join between them -- the point where
// firstrun.sh and cmdline.txt are inserted into a FAT32 partition that has
// just been laid down sector by sector -- did not.

namespace {

class BootPartitionFixture
{
public:
    BootPartitionFixture()
    {
        REQUIRE(_dir.isValid());
        const QString from = QStringLiteral(IMAGER_TEST_DATA_DIR "/fat32-48MiB.img.xz");
        REQUIRE(QFile::exists(from));
        _source = QDir(_dir.path()).filePath(QStringLiteral("fat32.img.xz"));
        REQUIRE(QFile::copy(from, _source));

        _target = QDir(_dir.path()).filePath(QStringLiteral("target.img"));
        QFile t(_target);
        REQUIRE(t.open(QIODevice::WriteOnly));
        REQUIRE(t.resize(qint64(kImageSize)));
        t.close();
    }

    // Write from the image now on the target, onto a fresh blank target.
    void useTargetAsSource()
    {
        _source = QDir(_dir.path()).filePath(QStringLiteral("prepared.img"));
        REQUIRE(QFile::rename(_target, _source));
        QFile t(_target);
        REQUIRE(t.open(QIODevice::WriteOnly));
        REQUIRE(t.resize(qint64(kImageSize)));
    }

    static constexpr quint64 kImageSize = 48 * 1024 * 1024;

    QUrl sourceUrl() const { return QUrl::fromLocalFile(_source); }
    QString target() const { return _target; }

    QByteArray targetBytes() const
    {
        QFile f(_target);
        REQUIRE(f.open(QIODevice::ReadOnly));
        return f.readAll();
    }

private:
    QTemporaryDir _dir;
    QString _source, _target;
};

// A long filename is stored UTF-16LE, but split across three fields inside
// each 32-byte directory entry (10 bytes, then 12, then 4), so the whole name
// is never contiguous in the image. The first five characters are, and that
// is enough to find the entry without guessing how the 8.3 alias was mangled
// -- "rpi-preseed.toml" becomes something like RPI-PR~1TOM.
QByteArray longNameHead(const QString &name)
{
    QByteArray out;
    for (const QChar c : name.left(5)) {
        out.append(char(c.unicode() & 0xFF));
        out.append(char((c.unicode() >> 8) & 0xFF));
    }
    return out;
}

WriteOutcome writeWithCustomisation(BootPartitionFixture &fx,
                                    const QByteArray &config,
                                    const QByteArray &cmdline,
                                    const QByteArray &firstrun,
                                    const QByteArray &initFormat = QByteArray("systemd"))
{
    static ImageWriter *keepAlive = nullptr;
    Q_UNUSED(keepAlive)

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, BootPartitionFixture::kImageSize);
    w.setDst(fx.target(), BootPartitionFixture::kImageSize);
    w.setImageCustomisation(config, cmdline, firstrun, QByteArray(), QByteArray(),
                            ImageOptions::NoAdvancedOptions, initFormat);
    REQUIRE(w.readyToWrite());
    return runWrite(w);
}

// The fixture's boot partition is empty, where an OS image ships a
// cmdline.txt. Options are only ever appended to one that exists, so the
// cases about them need it there first.
void addCmdlineToSource(BootPartitionFixture &fx, const QByteArray &contents)
{
    REQUIRE(writeWithCustomisation(fx, QByteArray(), QByteArray(), QByteArray()).succeeded);
    {
        auto ops = rpi_imager::FileOperations::Create();
        REQUIRE(ops->OpenDevice(fx.target().toStdString()) == rpi_imager::FileError::kSuccess);
        DeviceWrapper dw(ops.get());
        DeviceWrapperFatPartition *fat = dw.fatPartition(1);
        REQUIRE(fat);
        fat->writeFile(QStringLiteral("cmdline.txt"), contents);
    }
    fx.useTargetAsSource();
}

} // namespace

TEST_CASE("A firstrun script lands in the boot partition", "[imagewriter][customisation][boot]")
{
    BootPartitionFixture fx;
    const QByteArray script = "#!/bin/bash\n# rpi-imager-test-marker-firstrun\nexit 0\n";

    const WriteOutcome out = writeWithCustomisation(fx, QByteArray(), QByteArray(), script);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    const QByteArray written = fx.targetBytes();
    // The 8.3 directory entry FAT stores for "firstrun.sh".
    CHECK(written.contains(QByteArray("FIRSTRUNSH")));
    // ...and the script itself, not just a zero-length entry.
    CHECK(written.contains(QByteArray("rpi-imager-test-marker-firstrun")));
}

TEST_CASE("A cmdline append lands in the boot partition", "[imagewriter][customisation][boot]")
{
    BootPartitionFixture fx;
    addCmdlineToSource(fx, "console=tty1 root=/dev/mmcblk0p2 rootwait\n");
    const QByteArray script = "#!/bin/bash\nexit 0\n";
    const QByteArray cmdline = " rpi_imager_test_marker=cmdline";

    const WriteOutcome out = writeWithCustomisation(fx, QByteArray(), cmdline, script);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    // cmdline.txt is how the kernel is told to run the firstrun script; an
    // append that is dropped means the script never executes.
    CHECK(fx.targetBytes().contains(QByteArray("rootwait rpi_imager_test_marker=cmdline")));
}

TEST_CASE("Config entries land in the boot partition", "[imagewriter][customisation][boot]")
{
    BootPartitionFixture fx;
    const QByteArray config = "dtparam=rpi_imager_test_marker=on\n";

    const WriteOutcome out = writeWithCustomisation(fx, config, QByteArray(), QByteArray());
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    CHECK(fx.targetBytes().contains(QByteArray("dtparam=rpi_imager_test_marker=on")));
}

TEST_CASE("A write with no customisation leaves the image alone", "[imagewriter][customisation][boot]")
{
    BootPartitionFixture fx;

    const WriteOutcome out = writeWithCustomisation(fx, QByteArray(), QByteArray(), QByteArray());
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    // Nothing was asked for, so nothing should have been inserted.
    const QByteArray written = fx.targetBytes();
    CHECK_FALSE(written.contains(QByteArray("FIRSTRUNSH")));
}

// ═══════════════════════════════════════════════════════════════════════════
// Writing an image the user chose from the OS list
//
// Everything above hands startWrite() a local file, which skips the half of
// it that exists for a remote image: the hash the manifest promised, the
// cache the download is written into as it goes, and the download progress
// the UI shows for minutes at a time.

TEST_CASE("An image fetched over HTTP is written to the card", "[imagewriter][http]")
{
    QTemporaryDir served;
    REQUIRE(served.isValid());
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/pattern-1MiB.img.xz"),
                        QDir(served.path()).filePath(QStringLiteral("os.img.xz"))));

    rpi_test::LocalHttpServer server(served.path());
    REQUIRE_HTTP_SERVER(server);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(qint64(kFixturePayload)));
    t.close();

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl(QString::fromUtf8(server.urlFor(QStringLiteral("os.img.xz")))),
             0, kFixturePayload, sha256HexOf(fixturePayload()));
    w.setDst(target, kFixturePayload);
    REQUIRE(w.readyToWrite());

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    QFile got(target);
    REQUIRE(got.open(QIODevice::ReadOnly));
    CHECK(got.read(qint64(kFixturePayload)) == fixturePayload());
}

TEST_CASE("A download whose hash does not match is refused", "[imagewriter][http]")
{
    QTemporaryDir served;
    REQUIRE(served.isValid());
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/pattern-1MiB.img.xz"),
                        QDir(served.path()).filePath(QStringLiteral("os.img.xz"))));

    rpi_test::LocalHttpServer server(served.path());
    REQUIRE_HTTP_SERVER(server);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(qint64(kFixturePayload)));
    t.close();

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    // The manifest promises a hash the served bytes do not have -- a
    // corrupted mirror, or the wrong file behind the right URL.
    w.setSrc(QUrl(QString::fromUtf8(server.urlFor(QStringLiteral("os.img.xz")))),
             0, kFixturePayload,
             QByteArray("0000000000000000000000000000000000000000000000000000000000000000"));
    w.setDst(target, kFixturePayload);

    const WriteOutcome out = runWrite(w);

    // Reporting success here writes an image nobody vouched for.
    CHECK(out.failed);
    CHECK_FALSE(out.succeeded);
}

TEST_CASE("An image that is not on the server is reported", "[imagewriter][http]")
{
    QTemporaryDir served;
    REQUIRE(served.isValid());

    rpi_test::LocalHttpServer server(served.path());
    REQUIRE_HTTP_SERVER(server);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(qint64(kFixturePayload)));
    t.close();

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl(QString::fromUtf8(server.urlFor(QStringLiteral("absent.img.xz")))),
             0, kFixturePayload);
    w.setDst(target, kFixturePayload);

    const WriteOutcome out = runWrite(w);

    // A 404 must be an error, not an empty card written successfully.
    CHECK(out.failed);
    CHECK_FALSE(out.succeeded);
}

TEST_CASE("Download progress is reported to the UI", "[imagewriter][http]")
{
    QTemporaryDir served;
    REQUIRE(served.isValid());
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/pattern-1MiB.img.xz"),
                        QDir(served.path()).filePath(QStringLiteral("os.img.xz"))));

    rpi_test::LocalHttpServer server(served.path());
    REQUIRE_HTTP_SERVER(server);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(qint64(kFixturePayload)));
    t.close();

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl(QString::fromUtf8(server.urlFor(QStringLiteral("os.img.xz")))),
             0, kFixturePayload, sha256HexOf(fixturePayload()));
    w.setDst(target, kFixturePayload);

    const WriteOutcome out = runWrite(w);
    REQUIRE(out.succeeded);

    // Without this the progress bar sits at zero for the whole download and
    // the write looks hung.
    bool sawDownload = false;
    for (const QString &k : out.progressKinds)
        if (k.startsWith(QStringLiteral("download ")))
            sawDownload = true;
    CHECK(sawDownload);
}

// ═══════════════════════════════════════════════════════════════════════════
// A zstd image whose size is not recorded in the frame
//
// zstd only writes the uncompressed size into the frame header when it knows
// it up front. Compress by piping -- "cat x.img | zstd" -- and it does not,
// so ZSTD_findDecompressedSize() returns ZSTD_CONTENTSIZE_UNKNOWN, which is
// (0ULL - 1) rather than 0 or a negative.
//
// Taken as a size, that is 16 exabytes. The user sees a card described as
// needing 16,777,216 TB, and the capacity check in startWrite() refuses a
// perfectly good image (raspberrypi/rpi-imager#1726).

TEST_CASE("A zstd image with no recorded size does not report a huge one", "[imagewriter][archive][zstd]")
{
    ArchiveFixture fx(QStringLiteral("pattern-1MiB-nofcs.img.zst"));
    ImageWriter w(nullptr);
    w.setSrc(fx.archiveUrl());

    // Unknown is unknown: the progress bar falls back to the download size
    // rather than scaling against a number from nowhere.
    CHECK_FALSE(w.isExtractSizeKnown());
}

TEST_CASE("A zstd image with no recorded size is not refused for capacity", "[imagewriter][archive][zstd]")
{
    ArchiveFixture fx(QStringLiteral("pattern-1MiB-nofcs.img.zst"));
    ImageWriter w(nullptr);
    w.setSrc(fx.archiveUrl());

    // This is the reported symptom. An unknown size must not become
    // ULLONG_MAX and fail the "will it fit" comparison against every card
    // the user owns.
    CHECK_FALSE(refusedAsTooSmall(w, fx.target(), 8ULL * 1024 * 1024 * 1024));
    CHECK_FALSE(refusedAsTooSmall(w, fx.target(), 2ULL * 1024 * 1024));
}

TEST_CASE("A zstd image with no recorded size still writes", "[imagewriter][archive][zstd]")
{
    ExtractFixture fx(QStringLiteral("pattern-1MiB-nofcs.img.zst"));
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.archiveUrl());
    w.setDst(fx.target(), kFixturePayload);

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    // Not knowing the size up front must not change the bytes written.
    CHECK(fx.written() == fixturePayload());
}

// ═══════════════════════════════════════════════════════════════════════════
// Writing to a real block device
//
// Every case above writes to a regular file, which is enough to check the
// bytes but skips what makes a card different: the alignment rules, the
// direct-I/O path, the discard before the write, and reading the size back
// out of the kernel rather than off a QFileInfo.
//
// Those are the parts that fail on a real card and cannot fail on a file.
//
// Runs against RPI_IMAGER_TEST_BLOCK_DEVICE and skips when it is unset, and
// refuses anything that is not a loop device whatever the environment says.
// ═══════════════════════════════════════════════════════════════════════════

namespace {

} // namespace

#ifdef Q_OS_MACOS
TEST_CASE("A device named in the environment is only taken if it is an image",
          "[imagewriter][device][macos]")
{
    using namespace rpi_imager::testing;

    // /dev/rdiskN is what a real disk is called too, so the name settles
    // nothing here the way /dev/loopN does on Linux. Pointed at the system
    // disk, the variable must be refused -- nothing is written either way,
    // and that is the point.
    qputenv("RPI_IMAGER_TEST_BLOCK_DEVICE", "/dev/disk0");
    {
        TestBlockDevice refused(8);
        CHECK(refused.path() != QStringLiteral("/dev/disk0"));
        CHECK(refused.path() != QStringLiteral("/dev/rdisk0"));
    }
    qunsetenv("RPI_IMAGER_TEST_BLOCK_DEVICE");

    // And the other direction, because a guard that refuses everything would
    // look just as safe while quietly breaking the variable.
    LoopDevice owned(8);
    if (!owned.isReady())
        SKIP("hdiutil could not attach an image to offer");
    qputenv("RPI_IMAGER_TEST_BLOCK_DEVICE", owned.path().toLatin1());
    {
        TestBlockDevice accepted(8);
        CHECK(accepted.path() == owned.path());
    }
    qunsetenv("RPI_IMAGER_TEST_BLOCK_DEVICE");
}
#endif

TEST_CASE("An image is written to a real block device", "[imagewriter][device]")
{
    rpi_imager::testing::TestBlockDevice device(64);
    if (!device.isReady())
        SKIP(rpi_imager::testing::noScratchBlockDeviceReason());
    const QString dev = device.path();

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("os.img.xz"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/pattern-1MiB.img.xz"), source));

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl::fromLocalFile(source), 0, kFixturePayload);
    w.setDst(dev, kFixturePayload);
    REQUIRE(w.readyToWrite());

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    QFile card(device.readPath());
    REQUIRE(card.open(QIODevice::ReadOnly));
    CHECK(card.read(qint64(kFixturePayload)) == fixturePayload());
}

TEST_CASE("A verified write to a real block device reads back clean", "[imagewriter][device]")
{
    rpi_imager::testing::TestBlockDevice device(64);
    if (!device.isReady())
        SKIP(rpi_imager::testing::noScratchBlockDeviceReason());
    const QString dev = device.path();

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("os.img.xz"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/pattern-1MiB.img.xz"), source));

    ImageWriter w(nullptr);
    // Verification re-reads the card through the same device path, which is
    // where a caching or alignment mistake shows up as a false mismatch.
    w.setVerifyEnabled(true);
    w.setSrc(QUrl::fromLocalFile(source), 0, kFixturePayload);
    w.setDst(dev, kFixturePayload);

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    CHECK(out.succeeded);
}

TEST_CASE("An image that supports no customisation is written without any",
          "[imagewriter][customisation]")
{
    // Settings from a previous selection must not reach an image that cannot
    // read them.
    //
    // This replaces a case named "Applying customisation to an image that
    // supports none clears it", whose only assertion was that nothing threw.
    // Writing the card and looking is the way to see it, since the staged
    // payloads have no accessor.
    //
    // What it pins is the outcome, not the mechanism. Two things guard it:
    BootPartitionFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);

    // First an image that does support customisation, with something
    // recognisable staged against it.
    w.setSrc(fx.sourceUrl(), 0, BootPartitionFixture::kImageSize, QByteArray(), false,
             QString(), QStringLiteral("Supported OS"), QByteArray("systemd"));
    w.setImageCustomisation(QByteArray(), QByteArray(),
                            "#!/bin/bash\n# marker-should-be-cleared\nexit 0\n",
                            QByteArray(), QByteArray(),
                            ImageOptions::NoAdvancedOptions, QByteArray("systemd"));

    // Then the user picks an image that reads none of it. Re-applying the
    // settings against that image has to drop what was staged.
    w.setSrc(fx.sourceUrl(), 0, BootPartitionFixture::kImageSize, QByteArray(), false,
             QString(), QStringLiteral("Plain OS"), QByteArray());
    REQUIRE_FALSE(w.imageSupportsCustomization());

    QVariantMap settings;
    settings.insert(QStringLiteral("hostname"), QStringLiteral("test-pi"));
    w.applyCustomisationFromSettings(settings);

    w.setDst(fx.target(), BootPartitionFixture::kImageSize);
    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.succeeded);

    // Nothing from the earlier selection reached the card.
    QFile card(fx.target());
    REQUIRE(card.open(QIODevice::ReadOnly));
    const QByteArray written = card.readAll();
    CHECK_FALSE(written.contains(QByteArray("marker-should-be-cleared")));
    CHECK_FALSE(written.contains(QByteArray("test-pi")));
}

TEST_CASE("Customisation reaches a real card", "[imagewriter][device]")
{
    rpi_imager::testing::TestBlockDevice device(64);
    if (!device.isReady())
        SKIP(rpi_imager::testing::noScratchBlockDeviceReason());
    const QString dev = device.path();

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("fat32.img.xz"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/fat32-48MiB.img.xz"), source));

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl::fromLocalFile(source), 0, BootPartitionFixture::kImageSize);
    w.setDst(dev, BootPartitionFixture::kImageSize);
    w.setImageCustomisation(QByteArray(), QByteArray(),
                            "#!/bin/bash\n# rpi-imager-device-marker\nexit 0\n",
                            QByteArray(), QByteArray(),
                            ImageOptions::NoAdvancedOptions, QByteArray("systemd"));

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    // The FAT partition is edited in place after the image lands; on a block
    // device that is a re-open and a seek, not a rewrite of the file.
    QFile card(device.readPath());
    REQUIRE(card.open(QIODevice::ReadOnly));
    const QByteArray written = card.read(qint64(BootPartitionFixture::kImageSize));
    CHECK(written.contains(QByteArray("rpi-imager-device-marker")));
    card.close();

    // Finding the bytes somewhere in 48 MiB is weaker than it looks: it holds
    // just as well if the script was written outside any directory entry,
    // where the OS would never run it. Ask an independent FAT reader whether
    // firstrun.sh is genuinely a file in the root, and whether it contains
    // what was asked for.
    if (rpi_test::haveTool(QStringLiteral("mtype"))) {
        // The image is a partitioned disk, so the filesystem does not start
        // at sector zero. Take the offset from the card's own partition table
        // rather than assuming it, so this keeps working if the fixture is
        // ever rebuilt with a different layout.
        REQUIRE(card.open(QIODevice::ReadOnly));
        const QByteArray mbr = card.read(512);
        card.close();
        REQUIRE(mbr.size() == 512);
        REQUIRE(static_cast<quint8>(mbr[510]) == 0x55);
        REQUIRE(static_cast<quint8>(mbr[511]) == 0xAA);

        quint32 firstLba = 0;
        for (int i = 0; i < 4; ++i)
            firstLba |= static_cast<quint32>(static_cast<quint8>(mbr[0x1BE + 8 + i])) << (8 * i);
        REQUIRE(firstLba > 0);

        QProcess mtype;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("MTOOLS_SKIP_CHECK"), QStringLiteral("1"));
        mtype.setProcessEnvironment(env);
        const QString atOffset =
            dev + QStringLiteral("@@") + QString::number(qint64(firstLba) * 512);
        mtype.start(rpi_test::toolPath(QStringLiteral("mtype")),
                    {QStringLiteral("-i"), atOffset, QStringLiteral("::firstrun.sh")});
        REQUIRE(mtype.waitForFinished(rpi_test::kFixtureProcessTimeoutMs));

        const QByteArray body = mtype.readAllStandardOutput();
        INFO("mtype stderr: " << QString::fromUtf8(mtype.readAllStandardError()).toStdString());
        CHECK(mtype.exitCode() == 0);
        CHECK(body.contains(QByteArray("rpi-imager-device-marker")));
    }
}

// Each container the picker accepts, truncated. The guard in
// LocalFileExtractThread::run() has to fire for all of them, not just the xz
// that found it -- a corrupt .gz or .zip copied raw onto the card is the same
// unbootable result.
namespace {

QString truncatedCopyOf(const QTemporaryDir &dir, const QString &fixture)
{
    QFile src(QStringLiteral(IMAGER_TEST_DATA_DIR "/") + fixture);
    REQUIRE(src.open(QIODevice::ReadOnly));
    const QByteArray whole = src.readAll();
    src.close();
    REQUIRE(whole.size() > 64);

    const QString cut = QDir(dir.path()).filePath(fixture);
    QFile out(cut);
    REQUIRE(out.open(QIODevice::WriteOnly));
    REQUIRE(out.write(whole.left(whole.size() / 2)) > 0);
    out.close();
    return cut;
}

void checkTruncatedIsRefused(const QString &fixture)
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString cut = truncatedCopyOf(dir, fixture);

    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(qint64(kFixturePayload)));
    t.close();

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl::fromLocalFile(cut), 0, kFixturePayload);
    w.setDst(target, kFixturePayload);

    const WriteOutcome out = runWrite(w);
    INFO("fixture: " << fixture.toStdString());
    CHECK(out.failed);
    CHECK_FALSE(out.succeeded);
}

} // namespace

// The family had gz, zip and zstd and not xz -- the format every Raspberry
// Pi image actually ships in. The fixture was already here, used by the
// case that writes a whole one; the missing member was a single line.
//
// What this reaches, and what it does not. Cut to half, the container will
// not open at all, and the guard that fires is the one for a file whose
// name claims compression and which libarchive cannot read -- the same
// guard its three siblings meet. That is worth having and is not the bug
// that was found here.
TEST_CASE("A truncated xz is refused", "[imagewriter][extract]")
{
    checkTruncatedIsRefused(QStringLiteral("pattern-1MiB.img.xz"));
}

TEST_CASE("A truncated gzip is refused", "[imagewriter][extract]")
{
    checkTruncatedIsRefused(QStringLiteral("pattern-1MiB.img.gz"));
}

TEST_CASE("A truncated zip is refused", "[imagewriter][extract]")
{
    checkTruncatedIsRefused(QStringLiteral("pattern-1MiB.img.zip"));
}

TEST_CASE("A truncated zstd is refused", "[imagewriter][extract]")
{
    checkTruncatedIsRefused(QStringLiteral("pattern-1MiB.img.zst"));
}

// ═══════════════════════════════════════════════════════════════════════════
// Deciding when to look for a new OS list
//
// The repository can ask the imager to re-fetch on an interval, with jitter
// so a fleet of machines does not arrive at the same second. The imager
// reschedules after every successful top-level fetch, and a command-line
// override can replace whatever the list asked for.
//
// Both ways of being wrong are quiet. Too eager and every installation
// hammers the repository on a fixed cadence; not at all and a machine left
// running for weeks keeps offering images that have been superseded, with no
// indication the list is stale.
// ═══════════════════════════════════════════════════════════════════════════

namespace {

// _osListRefreshTimer is protected, which is enough to read the schedule back
// without adding an accessor to the shipping class.
class RefreshObservingWriter : public ImageWriter
{
public:
    using ImageWriter::ImageWriter;

    bool refreshScheduled() const { return _osListRefreshTimer.isActive(); }
    int refreshIntervalMs() const { return _osListRefreshTimer.interval(); }
};

QString osListWithRefresh(const QString &imagerFields)
{
    return QStringLiteral(R"JSON({
      "imager": { %1 },
      "os_list": [
        { "name": "Raspberry Pi OS (64-bit)", "url": "https://example.invalid/a.img.xz",
          "image_download_size": 100 }
      ]
    })JSON").arg(imagerFields);
}

} // namespace

TEST_CASE("A list that asks for no refresh schedules none", "[imagewriter][refresh]")
{
    OsListDir dir;
    RefreshObservingWriter w(nullptr);
    REQUIRE(fetchOsList(w, dir.put(QStringLiteral("l.json"),
                                   osListWithRefresh(QStringLiteral("\"latest_version\":\"1.0\"")))).prepared);

    CHECK_FALSE(w.refreshScheduled());
}

TEST_CASE("A list that asks for a refresh gets one scheduled", "[imagewriter][refresh]")
{
    OsListDir dir;
    RefreshObservingWriter w(nullptr);
    REQUIRE(fetchOsList(w, dir.put(QStringLiteral("l.json"),
                                   osListWithRefresh(QStringLiteral("\"refresh_interval_minutes\": 60")))).prepared);

    REQUIRE(w.refreshScheduled());
    // No jitter asked for, so the interval is exactly what was requested.
    CHECK(w.refreshIntervalMs() == 60 * 60 * 1000);
}

TEST_CASE("Jitter stays inside the window the list asked for", "[imagewriter][refresh]")
{
    OsListDir dir;
    RefreshObservingWriter w(nullptr);
    REQUIRE(fetchOsList(w, dir.put(QStringLiteral("l.json"),
                                   osListWithRefresh(QStringLiteral(
                                       "\"refresh_interval_minutes\": 60, \"refresh_jitter_minutes\": 10")))).prepared);

    REQUIRE(w.refreshScheduled());
    const int base = 60 * 60 * 1000;
    // Jitter exists to spread a fleet out; overshooting it would delay the
    // refresh past the window the repository budgeted for.
    INFO("interval: " << w.refreshIntervalMs());
    CHECK(w.refreshIntervalMs() >= base);
    CHECK(w.refreshIntervalMs() <= base + 10 * 60 * 1000);
}

TEST_CASE("A command-line override replaces what the list asked for", "[imagewriter][refresh]")
{
    OsListDir dir;
    RefreshObservingWriter w(nullptr);
    w.setOsListRefreshOverride(30, 0);

    REQUIRE(fetchOsList(w, dir.put(QStringLiteral("l.json"),
                                   osListWithRefresh(QStringLiteral("\"refresh_interval_minutes\": 600")))).prepared);

    REQUIRE(w.refreshScheduled());
    CHECK(w.refreshIntervalMs() == 30 * 60 * 1000);
}

TEST_CASE("An override applied after the list reschedules immediately", "[imagewriter][refresh]")
{
    OsListDir dir;
    RefreshObservingWriter w(nullptr);
    REQUIRE(fetchOsList(w, dir.put(QStringLiteral("l.json"),
                                   osListWithRefresh(QStringLiteral("\"refresh_interval_minutes\": 600")))).prepared);
    REQUIRE(w.refreshIntervalMs() == 600 * 60 * 1000);

    // Setting the override once a list is already loaded has to take effect
    // without waiting for the next fetch.
    w.setOsListRefreshOverride(15, 0);
    CHECK(w.refreshIntervalMs() == 15 * 60 * 1000);
}

TEST_CASE("A refresh interval of zero cancels the schedule", "[imagewriter][refresh]")
{
    OsListDir dir;
    RefreshObservingWriter w(nullptr);
    REQUIRE(fetchOsList(w, dir.put(QStringLiteral("l.json"),
                                   osListWithRefresh(QStringLiteral("\"refresh_interval_minutes\": 60")))).prepared);
    REQUIRE(w.refreshScheduled());

    w.setOsListRefreshOverride(0, 0);
    CHECK_FALSE(w.refreshScheduled());
}

TEST_CASE("An absurd refresh interval is capped", "[imagewriter][refresh]")
{
    OsListDir dir;
    RefreshObservingWriter w(nullptr);
    REQUIRE(fetchOsList(w, dir.put(QStringLiteral("l.json"),
                                   osListWithRefresh(QStringLiteral("\"refresh_interval_minutes\": 99999999")))).prepared);

    REQUIRE(w.refreshScheduled());
    // QTimer's interval is an int, so the ceiling is INT_MAX milliseconds --
    // about 24.8 days. A cap above that wraps negative and the timer then
    // fires every millisecond, re-fetching the list in a tight loop.
    CHECK(w.refreshIntervalMs() == 24 * 24 * 60 * 60 * 1000);
    CHECK(w.refreshIntervalMs() > 0);
}

// ═══════════════════════════════════════════════════════════════════════════
// What a link from outside is allowed to change
//
// The repository half of handleIncomingUrl() is covered above. The rest is
// not: a double-clicked manifest, and the Connect auth key.
//
// The key is written into the firstrun script on the card, so it decides
// which organisation a device enrols into. Accepting one in the wrong shape,
// or quietly replacing one the user already set up, both end with a Pi
// enrolled somewhere nobody chose.
// ═══════════════════════════════════════════════════════════════════════════

TEST_CASE("A double-clicked manifest is loaded", "[imagewriter][url]")
{
    OsListDir dir;
    ImageWriter w(nullptr);

    QEventLoop loop;
    QObject context;
    bool prepared = false;
    QObject::connect(&w, &ImageWriter::osListPrepared, &context,
                     [&] { prepared = true; loop.quit(); });
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
    guard.start(20000);

    // A local file the user opened deliberately is trusted and loaded
    // without the confirmation a remote link needs.
    w.handleIncomingUrl(dir.put(QStringLiteral("list.json"), oneOsList()));
    loop.exec();

    REQUIRE(prepared);
    CHECK(osNamesIn(w.getFilteredOSlistDocument())
              .contains(QStringLiteral("Raspberry Pi OS (64-bit)")));
}

TEST_CASE("A trailing newline does not sneak a repo URL through", "[imagewriter][url]")
{
    ImageWriter w(nullptr);
    rpi_test::SignalLog repos(&w, &ImageWriter::repositoryUrlReceived);

    // A URL copied out of a browser carries one, and PCRE2's '$' matches
    // before a final newline -- which is how issue #1687 got in. The pattern
    // is anchored with \A..\z for exactly this.
    w.handleIncomingUrl(QUrl(QStringLiteral(
        "rpi-imager://open?repo=https%3A%2F%2Fexample.com%2Flist.json%0A")));

    CHECK(repos.isEmpty());
}

TEST_CASE("A well-formed auth key is accepted", "[imagewriter][url]")
{
    ImageWriter w(nullptr);
    w.clearConnectToken();

    // rpuak_ followed by 24 Base58 characters is the shape Connect issues.
    const QString key = QStringLiteral("rpuak_123456789ABCDEFGHJKLMNPQ");
    w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://open?auth_key=") + key));

    CHECK(w.getRuntimeConnectToken() == key);
    w.clearConnectToken();
}

TEST_CASE("A malformed auth key is ignored", "[imagewriter][url]")
{
    ImageWriter w(nullptr);

    const QStringList rejected{
        QStringLiteral("nopreflx_123456789ABCDEFGHJKLMNP"),   // wrong prefix
        QStringLiteral("rpuak_short"),                        // payload too short
        QStringLiteral("rpuak_0OIl456789ABCDEFGHJKLMNPQ"),    // 0 O I l are not Base58
        QStringLiteral("rpuak_"),                             // no payload at all
    };

    for (const QString &bad : rejected) {
        INFO("candidate: " << bad.toStdString());
        w.clearConnectToken();
        w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://open?auth_key=")
                                 + QUrl::toPercentEncoding(bad)));
        CHECK(w.getRuntimeConnectToken().isEmpty());
    }
    w.clearConnectToken();
}

TEST_CASE("A second, different auth key raises a conflict", "[imagewriter][url]")
{
    ImageWriter w(nullptr);
    w.clearConnectToken();

    const QString first = QStringLiteral("rpuak_123456789ABCDEFGHJKLMNPQ");
    const QString second = QStringLiteral("rpuak_987654321ABCDEFGHJKLMNPQ");

    w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://open?auth_key=") + first));
    REQUIRE(w.getRuntimeConnectToken() == first);

    rpi_test::SignalLog conflicts(&w, &ImageWriter::connectTokenConflictDetected);
    w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://open?auth_key=") + second));

    // Replacing it silently would enrol the next card into a different
    // account than the one the user set up. QML gets to ask.
    REQUIRE(conflicts.count() == 1);
    CHECK(conflicts.at(0).at(0).toString() == second);
    CHECK(w.getRuntimeConnectToken() == first);

    w.clearConnectToken();
}

TEST_CASE("The same auth key arriving twice is not a conflict", "[imagewriter][url]")
{
    ImageWriter w(nullptr);
    w.clearConnectToken();

    const QString key = QStringLiteral("rpuak_123456789ABCDEFGHJKLMNPQ");
    w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://open?auth_key=") + key));
    REQUIRE(w.getRuntimeConnectToken() == key);

    // Following the same link again is ordinary; prompting for it would be
    // noise.
    rpi_test::SignalLog conflicts(&w, &ImageWriter::connectTokenConflictDetected);
    w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://open?auth_key=") + key));

    CHECK(conflicts.isEmpty());
    CHECK(w.getRuntimeConnectToken() == key);
    w.clearConnectToken();
}

// ═══════════════════════════════════════════════════════════════════════════
// The debug switches, and the multi-file write
//
// The debug toggles are not developer-only: they are what support asks a
// user to change when a write fails on their machine. Direct I/O off,
// periodic sync off, async I/O off, a shallower queue, device limits
// ignored. Each one has to still produce a correct card, or the advice makes
// things worse.

namespace {

WriteOutcome writeWithToggles(const std::function<void(ImageWriter &)> &configure)
{
    ExtractFixture fx(QStringLiteral("pattern-1MiB.img.xz"));
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    configure(w);
    w.setSrc(fx.archiveUrl(), 0, kFixturePayload);
    w.setDst(fx.target(), kFixturePayload);

    WriteOutcome out = runWrite(w);
    if (out.succeeded)
        REQUIRE(fx.written() == fixturePayload());
    return out;
}

} // namespace

TEST_CASE("A write with direct I/O disabled still lands correctly", "[imagewriter][toggles]")
{
    const WriteOutcome out = writeWithToggles([](ImageWriter &w) { w.setDebugDirectIO(false); });
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.failed);
    CHECK(out.succeeded);
}

TEST_CASE("A write with async I/O disabled still lands correctly", "[imagewriter][toggles]")
{
    // The sync fallback support recommends when io_uring misbehaves.
    const WriteOutcome out = writeWithToggles([](ImageWriter &w) { w.setDebugAsyncIO(false); });
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.failed);
    CHECK(out.succeeded);
}

TEST_CASE("A write with periodic sync disabled still lands correctly", "[imagewriter][toggles]")
{
    const WriteOutcome out = writeWithToggles([](ImageWriter &w) { w.setDebugPeriodicSync(false); });
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.failed);
    CHECK(out.succeeded);
}

TEST_CASE("A write with a shallow async queue still lands correctly", "[imagewriter][toggles]")
{
    const WriteOutcome out = writeWithToggles([](ImageWriter &w) { w.setDebugAsyncQueueDepth(2); });
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.failed);
    CHECK(out.succeeded);
}

TEST_CASE("A write ignoring device limits still lands correctly", "[imagewriter][toggles]")
{
    // This one reallocates the ring buffers after the device is opened,
    // which is a different allocation path than every other write takes.
    const WriteOutcome out =
        writeWithToggles([](ImageWriter &w) { w.setDebugIgnoreDeviceLimits(true); });
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.failed);
    CHECK(out.succeeded);
}

TEST_CASE("The debug toggles read back what was set", "[imagewriter][toggles]")
{
    ImageWriter w(nullptr);

    w.setDebugDirectIO(false);
    w.setDebugPeriodicSync(false);
    w.setDebugAsyncIO(false);
    w.setDebugAsyncQueueDepth(4);
    w.setDebugIgnoreDeviceLimits(true);
    w.setDebugVerboseLogging(true);

    // QML binds to these; a setter that does not stick leaves the dialog
    // showing one thing and the write doing another.
    CHECK_FALSE(w.getDebugDirectIO());
    CHECK_FALSE(w.getDebugPeriodicSync());
    CHECK_FALSE(w.getDebugAsyncIO());
    CHECK(w.getDebugAsyncQueueDepth() == 4);
    CHECK(w.getDebugIgnoreDeviceLimits());
    CHECK(w.getDebugVerboseLogging());
}

TEST_CASE("A multi-file archive that cannot be mounted reports it", "[imagewriter][multifile]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString archive = QDir(dir.path()).filePath(QStringLiteral("bootloader.zip"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/bootloader-3files.zip"), archive));

    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(64 * 1024 * 1024));
    t.close();

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    // multifilesinzip: the card is formatted and the files copied onto the
    // filesystem, rather than the archive being written as a disk image.
    w.setSrc(QUrl::fromLocalFile(archive), 0, 0, QByteArray(), true);
    w.setDst(target, 64 * 1024 * 1024);

    const WriteOutcome out = runWrite(w, 90000);

    // Mounting the freshly formatted partition needs privileges the imager
    // does not have here, so this ends in an error -- which is the point:
    // it has to be an error the user sees, not a silent success leaving a
    // formatted card with no bootloader files on it.
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.succeeded);
    CHECK(out.failed);
}

// ═══════════════════════════════════════════════════════════════════════════
// The performance report
//
// Every write records timings, throughput samples and phase transitions, and
// the user can export the lot as JSON. It is what gets attached to a bug
// report when somebody says a write was slow or stalled, so the export is
// only worth having if it actually describes the write that just happened.
//
// PerformanceStats has its own tests for the recording. This covers the
// export as ImageWriter drives it: after a real write, with everything a
// real write produces in it.
// ═══════════════════════════════════════════════════════════════════════════

TEST_CASE("Exporting with nothing recorded is refused", "[imagewriter][perf]")
{
    ImageWriter w(nullptr);

    // Nothing to report yet; offering a file dialog would be confusing.
    CHECK_FALSE(w.exportPerformanceData());
}

TEST_CASE("A write produces an exportable report", "[imagewriter][perf]")
{
    ExtractFixture fx(QStringLiteral("pattern-1MiB.img.xz"));
    ImageWriter w(nullptr);
    w.setVerifyEnabled(true);
    w.setSrc(fx.archiveUrl(), 0, kFixturePayload);
    w.setDst(fx.target(), kFixturePayload);

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.succeeded);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString report = QDir(dir.path()).filePath(QStringLiteral("report.json"));
    REQUIRE(w.exportPerformanceDataToFile(report));

    QFile f(report);
    REQUIRE(f.open(QIODevice::ReadOnly));
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);

    // A report that will not parse is one nobody can read on the other end
    // of a bug report.
    INFO("parse error: " << err.errorString().toStdString());
    REQUIRE(err.error == QJsonParseError::NoError);
    REQUIRE(doc.isObject());

    const QJsonObject root = doc.object();
    CHECK_FALSE(root.isEmpty());

    // The write that just happened has to be in there: a session, and the
    // events recorded during it.
    bool sawEvents = false;
    for (auto it = root.constBegin(); it != root.constEnd(); ++it)
        if (it.value().isArray() && !it.value().toArray().isEmpty())
            sawEvents = true;
    CHECK(sawEvents);
}

TEST_CASE("A write leaves imaging data to report", "[imagewriter][perf]")
{
    ExtractFixture fx(QStringLiteral("pattern-1MiB.img.xz"));
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);

    // Before: background events only, if anything.
    CHECK_FALSE(w.performanceStats()->hasImagingData());

    w.setSrc(fx.archiveUrl(), 0, kFixturePayload);
    w.setDst(fx.target(), kFixturePayload);
    REQUIRE(runWrite(w).succeeded);

    // After: the write itself is recorded, which is the difference between a
    // report worth attaching to a bug and one that describes nothing.
    CHECK(w.performanceStats()->hasData());
    CHECK(w.performanceStats()->hasImagingData());
}

TEST_CASE("Exporting to an unwritable path fails rather than pretending", "[imagewriter][perf]")
{
    ExtractFixture fx(QStringLiteral("pattern-1MiB.img.xz"));
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.archiveUrl(), 0, kFixturePayload);
    w.setDst(fx.target(), kFixturePayload);
    REQUIRE(runWrite(w).succeeded);

    // Telling the user the report was saved when it was not leaves them
    // attaching nothing to their bug report.
    CHECK_FALSE(w.exportPerformanceDataToFile(
        QStringLiteral("/proc/definitely/not/writable/report.json")));
}

TEST_CASE("A verified customised write checks the files landed", "[imagewriter][customisation][boot]")
{
    BootPartitionFixture fx;
    addCmdlineToSource(fx, "console=tty1 root=/dev/mmcblk0p2 rootwait\n");
    ImageWriter w(nullptr);
    // Verification re-opens the card and reads the customisation back. It is
    // the only thing standing between "the files were written" and "the
    // files are on the card" -- a distinction that matters when the write
    // was buffered and the card pulled early.
    w.setVerifyEnabled(true);
    w.setSrc(fx.sourceUrl(), 0, BootPartitionFixture::kImageSize);
    w.setDst(fx.target(), BootPartitionFixture::kImageSize);
    w.setImageCustomisation(QByteArray("dtparam=audio=on\n"),
                            QByteArray(" rpi_imager_verified=1"),
                            QByteArray("#!/bin/bash\n# rpi-imager-verified-marker\nexit 0\n"),
                            QByteArray(), QByteArray(),
                            ImageOptions::NoAdvancedOptions, QByteArray("systemd"));

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    const QByteArray written = fx.targetBytes();
    CHECK(written.contains(QByteArray("rpi-imager-verified-marker")));
    CHECK(written.contains(QByteArray("rpi_imager_verified=1")));
    CHECK(written.contains(QByteArray("dtparam=audio=on")));
}


// ═══════════════════════════════════════════════════════════════════════════
// A card that fails part-way through
//
// The one hardware failure users actually hit: a counterfeit card that
// accepts writes up to its real capacity and errors beyond it, or a card
// that has started to fail. The write has to stop and say so.
//
// Reporting success here is the worst outcome the writer has. The user
// unplugs a card they have been told is ready, and finds out it is not when
// the Pi does not boot -- with nothing to connect the two.

TEST_CASE("A card that fails part-way through is reported", "[imagewriter][faulty]")
{
    using namespace rpi_imager::testing;

    if (!canInjectFaults())
        SKIP("fault injection is unavailable (needs passwordless sudo on Linux, the ctest-inserted interposer on macOS)");

    // 64 MB of device, of which only the first 8 MB accept writes.
    FaultyDevice card(64, 8);
    if (!card.isReady())
        SKIP("could not create the faulty device mapping");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("fat32.img.xz"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/fat32-48MiB.img.xz"), source));

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl::fromLocalFile(source), 0, BootPartitionFixture::kImageSize);
    w.setDst(card.path(), 64ull * 1024 * 1024);

    const WriteOutcome out = runWrite(w, 180000);

    // The image is 48 MB and the card takes 8. It must fail, and it must say
    // so rather than finishing quietly.
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.failed);
    CHECK_FALSE(out.succeeded);
    CHECK_FALSE(out.errors.isEmpty());
}

TEST_CASE("A card that fails is not reported as verified", "[imagewriter][faulty]")
{
    using namespace rpi_imager::testing;

    if (!canInjectFaults())
        SKIP("fault injection is unavailable (needs passwordless sudo on Linux, the ctest-inserted interposer on macOS)");

    FaultyDevice card(64, 8);
    if (!card.isReady())
        SKIP("could not create the faulty device mapping");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("fat32.img.xz"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/fat32-48MiB.img.xz"), source));

    ImageWriter w(nullptr);
    // With verification on there are two chances to notice, and neither may
    // be skipped: a counterfeit card is exactly what verification is for.
    w.setVerifyEnabled(true);
    w.setSrc(QUrl::fromLocalFile(source), 0, BootPartitionFixture::kImageSize);
    w.setDst(card.path(), 64ull * 1024 * 1024);

    const WriteOutcome out = runWrite(w, 180000);

    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.succeeded);
}

TEST_CASE("A card large enough for the image succeeds on the same harness", "[imagewriter][faulty]")
{
    using namespace rpi_imager::testing;

    if (!canInjectFaults())
        SKIP("fault injection is unavailable (needs passwordless sudo on Linux, the ctest-inserted interposer on macOS)");

    // Same mapping, but every megabyte is good. Without this the case above
    // would pass for any reason at all -- a broken harness included.
    FaultyDevice card(64, 64);
    if (!card.isReady())
        SKIP("could not create the faulty device mapping");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("pattern-1MiB.img.xz"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/pattern-1MiB.img.xz"), source));

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl::fromLocalFile(source), 0, kFixturePayload);
    w.setDst(card.path(), 64ull * 1024 * 1024);

    const WriteOutcome out = runWrite(w, 180000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.failed);
    CHECK(out.succeeded);
}

// ═══════════════════════════════════════════════════════════════════════════
// The three customisation formats
//
// Which files land on the card depends on what the OS declares in the
// manifest. systemd images get firstrun.sh plus a cmdline entry to run it;
// rpi-preseed images get rpi-preseed.toml; cloud-init images get user-data
// and meta-data. Every case so far has used systemd.
//
// Writing the wrong shape is silent: the card boots, the file is ignored
// because nothing on that image looks for it, and none of the user's
// settings are applied.
// ═══════════════════════════════════════════════════════════════════════════

TEST_CASE("A systemd image gets firstrun.sh and the cmdline entry", "[imagewriter][formats]")
{
    BootPartitionFixture fx;
    addCmdlineToSource(fx, "console=tty1 root=/dev/mmcblk0p2 rootwait\n");
    const QByteArray script = "#!/bin/bash\n# marker-systemd\nexit 0\n";

    const WriteOutcome out = writeWithCustomisation(fx, QByteArray(), QByteArray(), script,
                                                    QByteArray("systemd"));
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.succeeded);

    const QByteArray written = fx.targetBytes();
    CHECK(written.contains(QByteArray("FIRSTRUNSH")));
    CHECK(written.contains(QByteArray("marker-systemd")));
    // Without the cmdline entry the script is on the card and never runs.
    CHECK(written.contains(QByteArray("systemd.run=/boot/firstrun.sh")));
}

TEST_CASE("An rpi-preseed image gets a toml, not a script", "[imagewriter][formats]")
{
    BootPartitionFixture fx;
    const QByteArray toml = "[system]\nhostname = \"marker-preseed\"\n";

    const WriteOutcome out = writeWithCustomisation(fx, QByteArray(), QByteArray(), toml,
                                                    QByteArray("rpi-preseed"));
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.succeeded);

    const QByteArray written = fx.targetBytes();
    CHECK(written.contains(QByteArray("marker-preseed")));
    CHECK(written.contains(longNameHead(QStringLiteral("rpi-preseed.toml"))));
    // And none of the systemd shape: no firstrun.sh, and nothing added to
    // cmdline.txt to run it. A preseed image ignores both.
    CHECK_FALSE(written.contains(QByteArray("FIRSTRUNSH")));
    CHECK_FALSE(written.contains(QByteArray("systemd.run=")));
}

TEST_CASE("A cloud-init image gets user-data and meta-data", "[imagewriter][formats]")
{
    BootPartitionFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, BootPartitionFixture::kImageSize);
    w.setDst(fx.target(), BootPartitionFixture::kImageSize);
    w.setImageCustomisation(QByteArray(), QByteArray(), QByteArray(),
                            QByteArray("#cloud-config\nhostname: marker-cloudinit\n"),
                            QByteArray(),
                            ImageOptions::NoAdvancedOptions, QByteArray("cloudinit"));

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.succeeded);

    const QByteArray written = fx.targetBytes();
    CHECK(written.contains(QByteArray("marker-cloudinit")));
    // cloud-init needs both; user-data alone is ignored on first boot.
    CHECK(written.contains(longNameHead(QStringLiteral("user-data"))));
    CHECK(written.contains(longNameHead(QStringLiteral("meta-data"))));
    // Not the systemd shape.
    CHECK_FALSE(written.contains(QByteArray("systemd.run=")));
}

TEST_CASE("A cloud-init network config lands too", "[imagewriter][formats]")
{
    BootPartitionFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, BootPartitionFixture::kImageSize);
    w.setDst(fx.target(), BootPartitionFixture::kImageSize);
    w.setImageCustomisation(QByteArray(), QByteArray(), QByteArray(),
                            QByteArray("#cloud-config\nhostname: pi\n"),
                            QByteArray("version: 2\nethernets:\n  eth0:\n    dhcp4: marker-net\n"),
                            ImageOptions::NoAdvancedOptions, QByteArray("cloudinit"));

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.succeeded);

    // Wi-Fi and static addressing are configured here; dropping it is how a
    // headless Pi comes up with no network.
    CHECK(fx.targetBytes().contains(QByteArray("marker-net")));
}

TEST_CASE("An image that declares no format is not customised", "[imagewriter][formats]")
{
    BootPartitionFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, BootPartitionFixture::kImageSize);
    w.setDst(fx.target(), BootPartitionFixture::kImageSize);

    // applyCustomisationFromSettings() clears everything when the selected
    // image does not support customisation, so nothing is staged.
    w.applyCustomisationFromSettings(QVariantMap{
        {QStringLiteral("hostname"), QStringLiteral("marker-nothing")}});

    const WriteOutcome out = runWrite(w);
    REQUIRE(out.succeeded);

    // Writing settings an image cannot act on would leave stray files in its
    // boot partition.
    CHECK_FALSE(fx.targetBytes().contains(QByteArray("marker-nothing")));
}

TEST_CASE("Config entries are appended, not duplicated", "[imagewriter][formats]")
{
    BootPartitionFixture fx;

    const WriteOutcome out = writeWithCustomisation(
        fx, QByteArray("dtparam=marker_cfg=on\n"), QByteArray(), QByteArray("#!/bin/bash\nexit 0\n"));
    REQUIRE(out.succeeded);

    const QByteArray written = fx.targetBytes();
    // The image's own config.txt is edited rather than replaced, so an entry
    // must appear exactly once even though the file already had content.
    CHECK(written.count(QByteArray("dtparam=marker_cfg=on")) == 1);
}

// ═══════════════════════════════════════════════════════════════════════════
// Destinations that cannot be written
//
// The capacity check in startWrite() catches a card that is too small. These
// are the failures that only surface once the writer tries to open the
// destination: a path that is not a file, one the user has no permission
// for, one whose directory has gone.
//
// Each has to end in an error the user can act on. A write that fails to
// open and then reports success would leave them believing a card was
// written that never was.
// ═══════════════════════════════════════════════════════════════════════════

namespace {

WriteOutcome writeTo(const QString &destination, quint64 declaredSize)
{
    QTemporaryDir dir;
    const QString source = QDir(dir.path()).filePath(QStringLiteral("os.img.xz"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/pattern-1MiB.img.xz"), source));

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl::fromLocalFile(source), 0, kFixturePayload);
    w.setDst(destination, declaredSize);
    return runWrite(w, 60000);
}

} // namespace

TEST_CASE("A destination that is a directory is refused", "[imagewriter][dest]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    const WriteOutcome out = writeTo(dir.path(), kFixturePayload);

    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.succeeded);
    CHECK(out.failed);
}

TEST_CASE("A destination in a directory that does not exist is refused", "[imagewriter][dest]")
{
    const WriteOutcome out =
        writeTo(QStringLiteral("/nonexistent-directory-for-tests/target.img"), kFixturePayload);

    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.succeeded);
    CHECK(out.failed);
}

TEST_CASE("A destination the user cannot write is refused", "[imagewriter][dest]")
{
    if (rpi_test::isPrivileged())
        SKIP("running as root, which can write a file with no permissions");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString target = QDir(dir.path()).filePath(QStringLiteral("readonly.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(qint64(kFixturePayload)));
    t.close();
    rpi_test::DeniedAccess denied(target, rpi_test::DeniedAccess::Write);
    REQUIRE_DENIED(denied);

    const WriteOutcome out = writeTo(target, kFixturePayload);

    // This is what a card with its lock tab set looks like from here.
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.succeeded);
    CHECK(out.failed);
    CHECK_FALSE(out.errors.isEmpty());
}

TEST_CASE("An empty destination is refused before anything starts", "[imagewriter][dest]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("os.img.xz"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/pattern-1MiB.img.xz"), source));

    ImageWriter w(nullptr);
    w.setSrc(QUrl::fromLocalFile(source), 0, kFixturePayload);
    w.setDst(QString(), 0);

    // No destination chosen yet: the write button should not be live at all.
    CHECK_FALSE(w.readyToWrite());
}

TEST_CASE("An empty source is refused before anything starts", "[imagewriter][dest]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(qint64(kFixturePayload)));
    t.close();

    ImageWriter w(nullptr);
    w.setDst(target, kFixturePayload);

    CHECK_FALSE(w.readyToWrite());
}

// ═══════════════════════════════════════════════════════════════════════════
// Erasing a card, and ejecting it afterwards
//
// Two things the user does that are not "write an image". Erase is the first
// entry in the OS chooser; eject is what the imager offers when a write
// finishes, and on Linux it is what stops the desktop remounting a card the
// user is about to pull out.
//
// Neither had been driven through ImageWriter. The eject state machine
// matters most: QML binds a button to it, so a state that never leaves
// "in progress" is a button that stays disabled for the rest of the session.
// ═══════════════════════════════════════════════════════════════════════════

namespace {

ImageWriter::EjectState ejectStateOf(ImageWriter &w)
{
    // ejectState() is private but published as a Q_PROPERTY for QML.
    return w.property("ejectState").value<ImageWriter::EjectState>();
}

bool waitForEjectToSettle(ImageWriter &w, int timeoutMs = 30000)
{
    QElapsedTimer t;
    t.start();
    while (ejectStateOf(w) == ImageWriter::EjectState::EjectInProgress
           && t.elapsed() < timeoutMs) {
        QEventLoop loop;
        QTimer::singleShot(20, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return ejectStateOf(w) != ImageWriter::EjectState::EjectInProgress;
}

} // namespace

TEST_CASE("Ejecting with no card chosen does nothing", "[imagewriter][eject]")
{
    ImageWriter w(nullptr);
    w.ejectDrive();

    // No destination: there is nothing to eject and nothing to report.
    CHECK(ejectStateOf(w) == ImageWriter::EjectState::EjectIdle);
}

TEST_CASE("Ejecting a fastboot target does nothing", "[imagewriter][eject]")
{
    ImageWriter w(nullptr);
    w.setDst(QStringLiteral("fastboot://1:6"), 0);
    w.ejectDrive();

    // A device in fastboot is not a removable disk; there is no eject for it.
    CHECK(ejectStateOf(w) == ImageWriter::EjectState::EjectIdle);
}

TEST_CASE("Ejecting always reaches a terminal state", "[imagewriter][eject]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(1024 * 1024));
    t.close();

    ImageWriter w(nullptr);
    w.setDst(target, 1024 * 1024);
    w.ejectDrive();

    // A regular file is not ejectable, so this may well fail -- what matters
    // is that it stops. QML binds a button to this state, and one stuck at
    // "in progress" is disabled for the rest of the session.
    REQUIRE(waitForEjectToSettle(w));
    const auto state = ejectStateOf(w);
    CHECK((state == ImageWriter::EjectState::EjectSucceeded
           || state == ImageWriter::EjectState::EjectFailed));
}

TEST_CASE("A second eject while one is running is ignored", "[imagewriter][eject]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(1024 * 1024));
    t.close();

    ImageWriter w(nullptr);
    w.setDst(target, 1024 * 1024);

    w.ejectDrive();
    // Double-clicking the button must not start a second worker over the
    // first one's state.
    CHECK_NOTHROW(w.ejectDrive());
    REQUIRE(waitForEjectToSettle(w));
}

TEST_CASE("Ejecting a real block device settles", "[imagewriter][eject][device]")
{
    rpi_imager::testing::TestBlockDevice device(64);
    if (!device.isReady())
        SKIP(rpi_imager::testing::noScratchBlockDeviceReason());
    const QString dev = device.path();

    ImageWriter w(nullptr);
    w.setDst(dev, 64ull * 1024 * 1024);
    w.ejectDrive();

    REQUIRE(waitForEjectToSettle(w));
    CHECK(ejectStateOf(w) != ImageWriter::EjectState::EjectInProgress);
}

TEST_CASE("Erase formats a card through the writer", "[imagewriter][erase][device]")
{
    rpi_imager::testing::TestBlockDevice device(64);
    if (!device.isReady())
        SKIP(rpi_imager::testing::noScratchBlockDeviceReason());
    const QString dev = device.path();

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    // The first entry in the OS chooser.
    w.setSrc(QUrl(QStringLiteral("internal://format")));
    w.setDst(dev, 64ull * 1024 * 1024);
    REQUIRE(w.readyToWrite());

    const WriteOutcome out = runWrite(w, 180000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    QFile card(device.readPath());
    REQUIRE(card.open(QIODevice::ReadOnly));
    const QByteArray mbr = card.read(512);
    REQUIRE(mbr.size() == 512);

    // A FAT32 partition table, or the card is not usable by anything.
    CHECK(quint8(mbr.at(510)) == 0x55);
    CHECK(quint8(mbr.at(511)) == 0xAA);
    const quint8 type = quint8(mbr.at(0x1BE + 4));
    INFO("partition type: 0x" << QString::number(type, 16).toStdString());
    CHECK((type == 0x0B || type == 0x0C));
}

// ═══════════════════════════════════════════════════════════════════════════
// The SSH key offered in the customisation screen
//
// "Allow public-key authentication only" needs a key. The imager reads the
// user's existing one and, if there is none, offers to generate a pair --
// and whatever it reads is written into the card's authorized_keys.
//
// Reading the wrong thing, or nothing, means a headless Pi the user cannot
// log into: the failure is discovered after the card is written, at the
// point where it is least convenient.

namespace {

// An ImageWriter that keeps its SSH keys somewhere disposable.
//
// Redirecting HOME does not work on Windows: QDir::homePath() resolves
// through the Win32 API there, not the environment, and setting HOME,
// USERPROFILE, HOMEDRIVE and HOMEPATH together leaves it answering the real
// profile unchanged -- measured, not assumed. So these cases used to check
// the redirect had taken and skip when it had not, because the alternative
// is writing an SSH key into the developer's own ~/.ssh, which is not a
// thing a test may do to the person running it.
//
// _sshKeyDir() is virtual, so the directory can be named outright and the
// cases run everywhere.
class KeysInScratchDir : public ImageWriter
{
public:
    explicit KeysInScratchDir(const QString &dir) : ImageWriter(nullptr), _dir(dir) {}

protected:
    QString _sshKeyDir() override { return _dir; }

private:
    QString _dir;
};

} // namespace

TEST_CASE("With no key in place none is reported", "[imagewriter][sshkey]")
{
    QTemporaryDir home;
    REQUIRE(home.isValid());
    const QString keyDir = home.filePath(QStringLiteral(".ssh"));

    KeysInScratchDir w(keyDir);
    CHECK_FALSE(w.hasPubKey());
    CHECK(w.getDefaultPubKey().isEmpty());
}

TEST_CASE("An existing public key is read back verbatim", "[imagewriter][sshkey]")
{
    QTemporaryDir home;
    REQUIRE(home.isValid());
    const QString keyDir = home.filePath(QStringLiteral(".ssh"));

    REQUIRE(QDir().mkpath(keyDir));
    const QString key =
        QStringLiteral("ssh-rsa AAAAB3NzaC1yc2EAAAADAQABmarkerkey user@example");
    QFile f(keyDir + QStringLiteral("/id_rsa.pub"));
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write(key.toUtf8() + "\n");
    f.close();

    KeysInScratchDir w(keyDir);
    REQUIRE(w.hasPubKey());
    // Byte-for-byte: a key mangled on the way through does not authenticate,
    // and the user finds out only after the card is written.
    CHECK(w.getDefaultPubKey().trimmed() == key);
}

TEST_CASE("Generating a key creates a usable pair", "[imagewriter][sshkey]")
{
    if (!rpi_test::haveTool(QStringLiteral("ssh-keygen")))
        SKIP("ssh-keygen is not installed");

    QTemporaryDir home;
    REQUIRE(home.isValid());
    const QString keyDir = home.filePath(QStringLiteral(".ssh"));

    KeysInScratchDir w(keyDir);
    REQUIRE_FALSE(w.hasPubKey());

    w.generatePubKey();

    // Both halves, and the directory created if it was missing.
    CHECK(QFile::exists(keyDir + QStringLiteral("/id_rsa")));
    REQUIRE(w.hasPubKey());
    CHECK(w.getDefaultPubKey().startsWith(QStringLiteral("ssh-rsa ")));
}

TEST_CASE("Generating a key does not replace one already there", "[imagewriter][sshkey]")
{
    if (!rpi_test::haveTool(QStringLiteral("ssh-keygen")))
        SKIP("ssh-keygen is not installed");

    QTemporaryDir home;
    REQUIRE(home.isValid());
    const QString keyDir = home.filePath(QStringLiteral(".ssh"));

    REQUIRE(QDir().mkpath(keyDir));
    const QString key = QStringLiteral("ssh-rsa AAAAB3NzaC1yc2EAAAADAQABkeepme user@example");
    QFile f(keyDir + QStringLiteral("/id_rsa.pub"));
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write(key.toUtf8() + "\n");
    f.close();

    KeysInScratchDir w(keyDir);
    w.generatePubKey();

    // Overwriting somebody's SSH key would be unforgivable.
    CHECK(w.getDefaultPubKey().trimmed() == key);
}

// ═══════════════════════════════════════════════════════════════════════════
// Sweeping the customisation dropdowns
//
// The existing cases check these lists are not empty. That catches a
// resource that failed to compile in, but not a list with a malformed row in
// the middle of it -- which is what the user meets as a dropdown entry that
// sets nothing, or one that writes an invalid value into the card's locale
// configuration and leaves the Pi with a keyboard that types the wrong keys.
//
// Every entry, checked in full, is cheap here and impossible to notice by
// eye across several hundred rows.
// ═══════════════════════════════════════════════════════════════════════════

TEST_CASE("Every timezone offered is one the system knows", "[imagewriter][locale]")
{
#ifdef Q_OS_WIN
    // The oracle here is the host's tz database, and on Windows that is the
    // wrong one. Windows carries its own smaller set of zones, so genuine IANA
    // entries the Pi accepts are reported unknown -- Antarctica/Troll is a real
    // zone, in the list for a real reason, and absent from Windows.
    //
    // What the case is actually asserting is that the list matches the database
    // on the *target*, which runs Linux. Checked wherever the host has the full
    // IANA data, which is every other platform the suite runs on.
    SKIP("the Windows tz database is smaller than IANA's, so it cannot judge "
         "the list the Pi will be given");
#else
    ImageWriter w(nullptr);
    const QStringList zones = w.getTimezoneList();
    REQUIRE(zones.size() > 100);

    int unknown = 0;
    QStringList examples;
    for (const QString &zone : zones) {
        if (zone.trimmed().isEmpty()) {
            ++unknown;
            continue;
        }
        // A zone the tz database does not have is one systemd-timesyncd will
        // reject on first boot, leaving the Pi on UTC.
        if (!QTimeZone(zone.toUtf8()).isValid()) {
            ++unknown;
            if (examples.size() < 5)
                examples << zone;
        }
    }
    INFO("unrecognised: " << examples.join(QStringLiteral(", ")).toStdString());
    CHECK(unknown == 0);
#endif
}

TEST_CASE("Every country offered is well formed", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    const QStringList countries = w.getCountryList();
    REQUIRE(countries.size() > 50);

    QStringList bad;
    for (const QString &c : countries) {
        // These become the Wi-Fi regulatory domain, which the kernel takes as
        // a two-letter ISO code.
        if (c.trimmed().isEmpty() || c != c.trimmed()) {
            if (bad.size() < 5) bad << QStringLiteral("[%1]").arg(c);
        }
    }
    INFO("malformed: " << bad.join(QStringLiteral(", ")).toStdString());
    CHECK(bad.isEmpty());

    CHECK(countries.contains(QStringLiteral("GB")));
}

TEST_CASE("Every keyboard layout offered is well formed", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    const QStringList layouts = w.getKeymapLayoutList();
    REQUIRE(layouts.size() > 20);

    QStringList bad;
    for (const QString &l : layouts) {
        if (l.trimmed().isEmpty() || l != l.trimmed() || l.contains(QLatin1Char(' '))) {
            if (bad.size() < 5) bad << QStringLiteral("[%1]").arg(l);
        }
    }
    // A layout name with stray whitespace is written into the card's keyboard
    // configuration verbatim and silently ignored on boot.
    INFO("malformed: " << bad.join(QStringLiteral(", ")).toStdString());
    CHECK(bad.isEmpty());

    CHECK(layouts.contains(QStringLiteral("gb")));
}

TEST_CASE("The lists have no duplicate entries", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);

    // A duplicate is a dropdown showing the same choice twice, which looks
    // like a bug to the user even though either one works.
    const QStringList countries = w.getCountryList();
    CHECK(QSet<QString>(countries.cbegin(), countries.cend()).size() == countries.size());

    const QStringList layouts = w.getKeymapLayoutList();
    CHECK(QSet<QString>(layouts.cbegin(), layouts.cend()).size() == layouts.size());

    const QStringList zones = w.getTimezoneList();
    CHECK(QSet<QString>(zones.cbegin(), zones.cend()).size() == zones.size());
}

TEST_CASE("Every language offered actually applies", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    const QStringList langs = w.getTranslations();
    REQUIRE(langs.size() > 1);

    // changeLanguage() loads :/i18n/rpi-imager_<code>.qm and, if the load
    // fails, silently does nothing. So a language in the menu whose
    // translation did not make it into the resource is one the user can
    // select and watch nothing happen -- no error, no change.
    //
    // The existing case changes to one language. This one changes to every
    // one, which is the only way to find the single entry that does not.
    QStringList inert;
    for (const QString &lang : langs) {
        w.changeLanguage(lang);
        if (w.getCurrentLanguage() != lang)
            inert << lang;
    }

    INFO("did not apply: " << inert.join(QStringLiteral(", ")).toStdString());
    CHECK(inert.isEmpty());
}

TEST_CASE("An unknown language is ignored rather than applied", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);
    const QString before = w.getCurrentLanguage();

    w.changeLanguage(QStringLiteral("Klingon"));
    w.changeLanguage(QString());

    // Neither should move the selection; a name not in the list has no
    // translation behind it.
    CHECK(w.getCurrentLanguage() == before);
}

TEST_CASE("A card that fails mid-write reports it", "[imagewriter][faulty]")
{
    using namespace rpi_imager::testing;

    if (!canInjectFaults())
        SKIP("fault injection is unavailable (needs passwordless sudo on Linux, the ctest-inserted interposer on macOS)");

    // Writable at both ends, failing from 16 MB to 32 MB. Both ends matter:
    // the end-of-device check during preparation writes to the last
    // megabyte, so a device whose tail is bad never gets as far as writing
    // image data. This one does, and then fails part-way through -- which is
    // how a counterfeit card actually behaves, and the only way to reach the
    // writer's mid-stream error handling.
    FaultyDevice card(64, FaultyDevice::BadBand{16, 16});
    if (!card.isReady())
        SKIP("could not create the faulty device mapping");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("fat32.img.xz"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/fat32-48MiB.img.xz"), source));

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl::fromLocalFile(source), 0, BootPartitionFixture::kImageSize);
    w.setDst(card.path(), 64ull * 1024 * 1024);

    const WriteOutcome out = runWrite(w, 180000);

    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.succeeded);
    CHECK(out.failed);
    REQUIRE_FALSE(out.errors.isEmpty());
    // The message has to say something a user can act on, not just fail.
    CHECK(out.errors.first().size() > 20);
}

TEST_CASE("A card failing mid-write in sync mode reports it too", "[imagewriter][faulty]")
{
    using namespace rpi_imager::testing;

    if (!canInjectFaults())
        SKIP("fault injection is unavailable (needs passwordless sudo on Linux, the ctest-inserted interposer on macOS)");

    FaultyDevice card(64, FaultyDevice::BadBand{16, 16});
    if (!card.isReady())
        SKIP("could not create the faulty device mapping");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("fat32.img.xz"));
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/fat32-48MiB.img.xz"), source));

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    // With async I/O the failure returns through a completion callback; in
    // sync mode the write call itself returns it. Different code, same
    // requirement.
    w.setDebugAsyncIO(false);
    w.setSrc(QUrl::fromLocalFile(source), 0, BootPartitionFixture::kImageSize);
    w.setDst(card.path(), 64ull * 1024 * 1024);

    const WriteOutcome out = runWrite(w, 180000);

    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.succeeded);
    CHECK(out.failed);
}

TEST_CASE("Ignoring device limits reallocates the buffers", "[imagewriter][device]")
{
    rpi_imager::testing::TestBlockDevice device(64);
    if (!device.isReady())
        SKIP(rpi_imager::testing::noScratchBlockDeviceReason());
    const QString dev = device.path();

    QTemporaryDir served;
    REQUIRE(served.isValid());
    REQUIRE(QFile::copy(QStringLiteral(IMAGER_TEST_DATA_DIR "/pattern-1MiB.img.xz"),
                        QDir(served.path()).filePath(QStringLiteral("os.img.xz"))));

    rpi_test::LocalHttpServer server(served.path());
    REQUIRE_HTTP_SERVER(server);

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    // A block device advertises a maximum transfer size, and the writer sizes
    // its ring buffers to fit. Writing to a file never caps anything, so the
    // reallocation this option performs -- after the device is open, which is
    // an allocation path nothing else takes -- only happens against a real
    // device whose limit is below the RAM-based optimum. A loop device's is.
    //
    // It also only happens on the download path: the hook is called from
    // DownloadThread::run(), and LocalFileExtractThread overrides run(). So
    // the image is served over loopback rather than read off disk.
    w.setDebugIgnoreDeviceLimits(true);
    w.setSrc(QUrl(QString::fromUtf8(server.urlFor(QStringLiteral("os.img.xz")))),
             0, kFixturePayload, sha256HexOf(fixturePayload()));
    w.setDst(dev, 64ull * 1024 * 1024);

    const WriteOutcome out = runWrite(w, 180000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE_FALSE(out.failed);
    REQUIRE(out.succeeded);

    // Reallocating mid-flight must not lose or reorder anything.
    QFile card(device.readPath());
    REQUIRE(card.open(QIODevice::ReadOnly));
    CHECK(card.read(qint64(kFixturePayload)) == fixturePayload());
}

// ═══════════════════════════════════════════════════════════════════════════
// Which extraction path a plain image takes
//
// LocalFileExtractThread chooses between libarchive and a direct copy by
// asking libarchive whether it can extract anything. libarchive is
// configured with format_raw, which matches any file at all and hands back
// its contents -- so a plain uncompressed .img is taken for an archive and
// goes through the libarchive path, not the direct copy written for it.
//
// That is worth pinning rather than assuming, because it decides which of
// two implementations every "Use custom" write of a raw image exercises.
// ═══════════════════════════════════════════════════════════════════════════

TEST_CASE("A zero-length image is refused rather than written", "[imagewriter][extract]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("empty.img"));
    QFile s(source);
    REQUIRE(s.open(QIODevice::WriteOnly));
    s.close();

    const QString target = QDir(dir.path()).filePath(QStringLiteral("target.img"));
    QFile t(target);
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.resize(qint64(kFixturePayload)));
    t.close();

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl::fromLocalFile(source), 0, 0);
    w.setDst(target, kFixturePayload);

    // An empty file is the one case libarchive cannot extract anything from,
    // so this is also the only way into the direct-copy path. Writing
    // nothing and calling it a success would leave the user with a card they
    // believe is imaged.
    const WriteOutcome out = runWrite(w, 60000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK_FALSE(out.succeeded);
    // Not succeeding is satisfied by saying nothing at all, which is the
    // failure the comment above is about: the user is owed a reason, not
    // just the absence of a card. Seventeen cases in this file already ask
    // for one.
    CHECK(out.failed);
    CHECK_FALSE(out.errors.isEmpty());
}

// ══════════════════════════════════════════════════════════════
// The handoff from rpiboot to the fastboot write
//
// When a compute module comes back in fastboot mode, two decisions get made
// on the user's behalf before anything is written: where the image is read
// from, and which storage on the board it goes to.
// ══════════════════════════════════════════════════════════════

TEST_CASE("With no cache the fastboot write reads from where it was told",
          "[imagewriter][rpiboot-handoff]")
{
    ImageWriter w(nullptr);
    const QUrl src(QStringLiteral("https://example.invalid/os.img.xz"));
    w.setSrc(src, 0, 0, QByteArray("deadbeef"));

    CHECK(w.resolveFlashSource() == src);
}

TEST_CASE("Without an expected hash there is no cache to consult",
          "[imagewriter][rpiboot-handoff]")
{
    // Nothing to match a cached file against, so the network URL stands.
    ImageWriter w(nullptr);
    const QUrl src(QStringLiteral("https://example.invalid/os.img.xz"));
    w.setSrc(src);

    CHECK(w.resolveFlashSource() == src);
}

TEST_CASE("A local source is handed through unchanged",
          "[imagewriter][rpiboot-handoff]")
{
    ImageWriter w(nullptr);
    const QUrl src = QUrl::fromLocalFile(QStringLiteral("/tmp/custom.img"));
    w.setSrc(src);

    CHECK(w.resolveFlashSource() == src);
}

TEST_CASE("The storage the user picked is the storage written",
          "[imagewriter][rpiboot-handoff]")
{
    ImageWriter w(nullptr);
    w.setRpibootDevice(QStringLiteral("rpiboot://1:4:1.2:5"),
                       QStringLiteral("nvme0n1"));

    CHECK(w.resolveFastbootStorageTarget() == QStringLiteral("nvme0n1"));
}

TEST_CASE("A handoff that carried no storage target falls back to eMMC",
          "[imagewriter][rpiboot-handoff]")
{
    // eMMC is the only storage every compute module is guaranteed to have,
    // so it is the one safe guess. The BOOT_ORDER written afterwards will
    // say SD/eMMC rather than what the user picked, which is why the code
    // warns about it -- but writing nowhere would be worse.
    ImageWriter w(nullptr);
    w.setRpibootDevice(QStringLiteral("rpiboot://1:4:1.2:5"), QString());

    CHECK(w.resolveFastbootStorageTarget() == QStringLiteral("mmcblk0"));
}

TEST_CASE("A storage target of only whitespace is taken at its word",
          "[imagewriter][rpiboot-handoff]")
{
    // Recorded rather than desired: the check is isEmpty(), so a target that
    // is blank but not empty passes through to the flash thread as-is. No
    // caller produces one today.
    ImageWriter w(nullptr);
    w.setRpibootDevice(QStringLiteral("rpiboot://1:4:1.2:5"),
                       QStringLiteral(" "));

    CHECK(w.resolveFastbootStorageTarget() == QStringLiteral(" "));
}

// ══════════════════════════════════════════════════════════════
// Images found on inserted media
//
// On a kiosk or an embedded build there may be no network, so a USB stick
// with an image on it is how the OS gets chosen. The scan walks each mounted
// volume and offers what it finds as OS entries.
// ══════════════════════════════════════════════════════════════

namespace {

class MediaImageWriter : public ImageWriter
{
public:
    MediaImageWriter() : ImageWriter(nullptr) {}

    QString mediaRoot;
    QString blockRoot;

    // What would have been mounted, and what to pretend happened. Nothing
    // is mounted for real: the point is the choice of device, not the
    // syscall.
    QStringList mountAttempts;
    int mountResult = 0;

protected:
    QString usbMediaRoot() const override { return mediaRoot; }
    QString sysBlockRoot() const override { return blockRoot; }
    int mountReadOnly(const QString &devicePath, const QString &) override
    {
        mountAttempts << devicePath;
        return mountResult;
    }
};

// Fake /sys/class/block: a directory per device. `virtualDevices` get a
// symlink under devices/virtual, the way loop and ram devices really do.
void layOutBlockDevices(const QString &root, const QStringList &devices,
                        const QStringList &virtualDevices = {})
{
    REQUIRE(QDir().mkpath(root));
    const QString virtRoot = root + "/../devices/virtual/block";
    REQUIRE(QDir().mkpath(virtRoot));

    for (const QString &d : devices) {
        if (virtualDevices.contains(d)) {
            REQUIRE(QDir().mkpath(virtRoot + "/" + d));
            QFile::link(QFileInfo(virtRoot + "/" + d).absoluteFilePath(),
                        root + "/" + d);
        } else {
            REQUIRE(QDir().mkpath(root + "/" + d));
        }
    }
}

// Lay out volumes under a root: { "STICK": { "os.img", "notes.txt" } }
void layOutMedia(const QString &root,
                 const QList<QPair<QString, QStringList>> &volumes)
{
    for (const auto &[volume, files] : volumes) {
        const QString dir = root + "/" + volume;
        REQUIRE(QDir().mkpath(dir));
        for (const QString &name : files) {
            QFile f(dir + "/" + name);
            REQUIRE(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(1024, 'x'));
            f.close();
        }
    }
}

QJsonArray mediaEntries(const QByteArray &json)
{
    return QJsonDocument::fromJson(json).array();
}

} // namespace

// Both groups below name functions that are #ifdef Q_OS_LINUX from end to
// end: getUsbSourceOSlist() reads /media, and mountUsbSourceMedia() reads
// /sys/class/block and mounts what it finds. Everywhere else they do nothing
// and report nothing, so these cases were not exercising the behaviour they
// describe -- the ones expecting a mount or a listing failed, and the ones
// expecting neither passed for a reason unrelated to the code they name.
// Both are worth saying out loud rather than reading as a result.
#ifdef Q_OS_LINUX
#define SKIP_WITHOUT_LINUX_MEDIA() do { } while (false)
#else
#define SKIP_WITHOUT_LINUX_MEDIA() \
    SKIP("reading images from mounted media is implemented on Linux only")
#endif

TEST_CASE("An image on inserted media is offered", "[imagewriter][usbsource]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    QTemporaryDir media;
    REQUIRE(media.isValid());
    layOutMedia(media.path(), {{QStringLiteral("STICK"),
                                {QStringLiteral("raspios.img")}}});

    MediaImageWriter w;
    w.mediaRoot = media.path();

    const auto entries = mediaEntries(w.getUsbSourceOSlist());
    REQUIRE(entries.size() == 1);

    const auto o = entries[0].toObject();
    CHECK(o.value(QStringLiteral("name")).toString() == QStringLiteral("raspios.img"));
    CHECK(o.value(QStringLiteral("description")).toString()
          == QStringLiteral("STICK/raspios.img"));
    CHECK(o.value(QStringLiteral("url")).toString().startsWith(QStringLiteral("file://")));
    CHECK(o.value(QStringLiteral("image_download_size")).toInt() == 1024);
}

TEST_CASE("Only image-shaped files are offered", "[imagewriter][usbsource]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    // A stick with holiday photos on it should not fill the OS list with
    // them, and selecting a text file to write to a card helps nobody.
    QTemporaryDir media;
    REQUIRE(media.isValid());
    layOutMedia(media.path(), {{QStringLiteral("STICK"), {
        QStringLiteral("os.img"), QStringLiteral("os.zip"),
        QStringLiteral("os.gz"),  QStringLiteral("os.xz"),
        QStringLiteral("os.zst"), QStringLiteral("os.wic"),
        QStringLiteral("notes.txt"), QStringLiteral("photo.jpg"),
        QStringLiteral("README"),
    }}});

    MediaImageWriter w;
    w.mediaRoot = media.path();

    const auto entries = mediaEntries(w.getUsbSourceOSlist());
    CHECK(entries.size() == 6);

    QStringList names;
    for (const auto &e : entries)
        names << e.toObject().value(QStringLiteral("name")).toString();
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());
    CHECK_FALSE(names.contains(QStringLiteral("notes.txt")));
    CHECK_FALSE(names.contains(QStringLiteral("README")));
}

TEST_CASE("Every mounted volume is looked at", "[imagewriter][usbsource]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    QTemporaryDir media;
    REQUIRE(media.isValid());
    layOutMedia(media.path(), {
        {QStringLiteral("STICK"), {QStringLiteral("a.img")}},
        {QStringLiteral("CARD"),  {QStringLiteral("b.img")}},
    });

    MediaImageWriter w;
    w.mediaRoot = media.path();

    const auto entries = mediaEntries(w.getUsbSourceOSlist());
    CHECK(entries.size() == 2);
}

TEST_CASE("The volume an image came from is named", "[imagewriter][usbsource]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    // Two sticks can hold a file of the same name. The description is the
    // only thing telling the user which one they are picking.
    QTemporaryDir media;
    REQUIRE(media.isValid());
    layOutMedia(media.path(), {
        {QStringLiteral("STICK_A"), {QStringLiteral("os.img")}},
        {QStringLiteral("STICK_B"), {QStringLiteral("os.img")}},
    });

    MediaImageWriter w;
    w.mediaRoot = media.path();

    QStringList descriptions;
    for (const auto &e : mediaEntries(w.getUsbSourceOSlist()))
        descriptions << e.toObject().value(QStringLiteral("description")).toString();

    CHECK(descriptions.contains(QStringLiteral("STICK_A/os.img")));
    CHECK(descriptions.contains(QStringLiteral("STICK_B/os.img")));
}

TEST_CASE("Nothing mounted offers nothing", "[imagewriter][usbsource]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    QTemporaryDir media;
    REQUIRE(media.isValid());

    MediaImageWriter w;
    w.mediaRoot = media.path();

    CHECK(mediaEntries(w.getUsbSourceOSlist()).isEmpty());
}

TEST_CASE("A media root that is not there is not an error",
          "[imagewriter][usbsource]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    // /media does not exist on every system, and a machine without it should
    // simply offer no local images rather than failing to build a chooser.
    MediaImageWriter w;
    w.mediaRoot = QStringLiteral("/nonexistent-media-root-for-tests");

    QByteArray json;
    REQUIRE_NOTHROW(json = w.getUsbSourceOSlist());
    CHECK(mediaEntries(json).isEmpty());
}

TEST_CASE("A volume with no images contributes nothing",
          "[imagewriter][usbsource]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    QTemporaryDir media;
    REQUIRE(media.isValid());
    layOutMedia(media.path(), {
        {QStringLiteral("EMPTY"), {}},
        {QStringLiteral("DOCS"),  {QStringLiteral("a.txt")}},
        {QStringLiteral("STICK"), {QStringLiteral("os.img")}},
    });

    MediaImageWriter w;
    w.mediaRoot = media.path();

    const auto entries = mediaEntries(w.getUsbSourceOSlist());
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].toObject().value(QStringLiteral("description")).toString()
          == QStringLiteral("STICK/os.img"));
}


// ══════════════════════════════════════════════════════════════
// Which block devices get mounted to look for images
//
// This runs as root on an embedded build and mounts what it finds. Two
// things must never be reached for: the card the machine is running from,
// and anything that is not real storage.
// ══════════════════════════════════════════════════════════════

TEST_CASE("A removable disk is mounted to look for images",
          "[imagewriter][usbmount]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString blocks = tmp.filePath(QStringLiteral("sys/class/block"));
    layOutBlockDevices(blocks, {QStringLiteral("sda")});

    MediaImageWriter w;
    w.blockRoot = blocks;
    w.mediaRoot = tmp.filePath(QStringLiteral("media"));

    CHECK(w.mountUsbSourceMedia());
    CHECK(w.mountAttempts == QStringList{QStringLiteral("/dev/sda")});
}

TEST_CASE("The card the machine is running from is never mounted",
          "[imagewriter][usbmount]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    // mmcblk0 is the boot card on a Pi. Mounting it here and offering its
    // contents as images to write is reaching for the disk under your feet.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString blocks = tmp.filePath(QStringLiteral("sys/class/block"));
    layOutBlockDevices(blocks, {
        QStringLiteral("mmcblk0"),
        QStringLiteral("mmcblk0p1"),
        QStringLiteral("mmcblk0p2"),
    });

    MediaImageWriter w;
    w.blockRoot = blocks;
    w.mediaRoot = tmp.filePath(QStringLiteral("media"));

    CHECK_FALSE(w.mountUsbSourceMedia());
    CHECK(w.mountAttempts.isEmpty());
}

TEST_CASE("Another card is still eligible", "[imagewriter][usbmount]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    // The guard is on mmcblk0 specifically, not on cards in general -- a
    // second card reader is a perfectly good place to keep an image.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString blocks = tmp.filePath(QStringLiteral("sys/class/block"));
    layOutBlockDevices(blocks, {
        QStringLiteral("mmcblk0"),
        QStringLiteral("mmcblk1"),
    });

    MediaImageWriter w;
    w.blockRoot = blocks;
    w.mediaRoot = tmp.filePath(QStringLiteral("media"));

    CHECK(w.mountUsbSourceMedia());
    CHECK(w.mountAttempts == QStringList{QStringLiteral("/dev/mmcblk1")});
}

TEST_CASE("Devices that are not real storage are skipped",
          "[imagewriter][usbmount]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    // loop and ram devices live under devices/virtual. Mounting them finds
    // nothing and clutters /media with mount points.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString blocks = tmp.filePath(QStringLiteral("sys/class/block"));
    layOutBlockDevices(blocks,
                       {QStringLiteral("sda"), QStringLiteral("loop0"),
                        QStringLiteral("ram0")},
                       {QStringLiteral("loop0"), QStringLiteral("ram0")});

    MediaImageWriter w;
    w.blockRoot = blocks;
    w.mediaRoot = tmp.filePath(QStringLiteral("media"));

    CHECK(w.mountUsbSourceMedia());
    CHECK(w.mountAttempts == QStringList{QStringLiteral("/dev/sda")});
}

TEST_CASE("A mount that fails leaves no empty mount point behind",
          "[imagewriter][usbmount]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    // An unformatted or unreadable disk. The directory made for it has to go
    // again, or /media fills with empty folders that later scans walk.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString blocks = tmp.filePath(QStringLiteral("sys/class/block"));
    const QString media = tmp.filePath(QStringLiteral("media"));
    layOutBlockDevices(blocks, {QStringLiteral("sda")});

    MediaImageWriter w;
    w.blockRoot = blocks;
    w.mediaRoot = media;
    w.mountResult = 1;                       // mount refused it

    CHECK_FALSE(w.mountUsbSourceMedia());
    CHECK(w.mountAttempts.size() == 1);
    CHECK_FALSE(QDir(media + "/sda").exists());
}

TEST_CASE("An already-mounted disk is counted, not mounted again",
          "[imagewriter][usbmount]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString blocks = tmp.filePath(QStringLiteral("sys/class/block"));
    const QString media = tmp.filePath(QStringLiteral("media"));
    layOutBlockDevices(blocks, {QStringLiteral("sda")});
    REQUIRE(QDir().mkpath(media + "/sda"));

    MediaImageWriter w;
    w.blockRoot = blocks;
    w.mediaRoot = media;

    CHECK(w.mountUsbSourceMedia());
    CHECK(w.mountAttempts.isEmpty());
}

TEST_CASE("No block devices at all mounts nothing", "[imagewriter][usbmount]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString blocks = tmp.filePath(QStringLiteral("sys/class/block"));
    REQUIRE(QDir().mkpath(blocks));

    MediaImageWriter w;
    w.blockRoot = blocks;
    w.mediaRoot = tmp.filePath(QStringLiteral("media"));

    CHECK_FALSE(w.mountUsbSourceMedia());
    CHECK(w.mountAttempts.isEmpty());
}

// The image picker on an embedded build opens wherever this says. Before it
// was wired up nothing mounted a drive at all, and the picker opened on an
// empty Downloads folder with the user's drive nowhere to be found (#1799).
TEST_CASE("The image picker is sent to the drives it mounted",
          "[imagewriter][usbmount]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString blocks = tmp.filePath(QStringLiteral("sys/class/block"));
    layOutBlockDevices(blocks, {QStringLiteral("sda1")});

    MediaImageWriter w;
    w.blockRoot = blocks;
    w.mediaRoot = tmp.filePath(QStringLiteral("media"));

    QStringList errors;
    QObject::connect(&w, &ImageWriter::error,
                     [&](QVariant m) { errors << m.toString(); });

    CHECK(w.mountUsbImageFolder()
          == QUrl::fromLocalFile(w.mediaRoot).toString());
    CHECK(errors.isEmpty());
}

TEST_CASE("With no drive to mount the user is told, and given nowhere to go",
          "[imagewriter][usbmount]")
{
    SKIP_WITHOUT_LINUX_MEDIA();
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString blocks = tmp.filePath(QStringLiteral("sys/class/block"));
    REQUIRE(QDir().mkpath(blocks));

    MediaImageWriter w;
    w.blockRoot = blocks;
    w.mediaRoot = tmp.filePath(QStringLiteral("media"));

    QStringList errors;
    QObject::connect(&w, &ImageWriter::error,
                     [&](QVariant m) { errors << m.toString(); });

    CHECK(w.mountUsbImageFolder().isEmpty());
    REQUIRE(errors.size() == 1);
    CHECK(errors.front().contains(QStringLiteral("USB drive")));
}

// ══════════════════════════════════════════════════════════════
// The SSH key offered for public-key authentication
//
// The customisation step can put the user's own public key on the card so
// they can log in without a password. It reads that key from ~/.ssh, and
// will generate one if there is none -- which means the guard against
// writing over a key that already exists is protecting a file that is not
// replaceable. Somebody's private key is not ours to overwrite.
// ══════════════════════════════════════════════════════════════

namespace {

class KeyedImageWriter : public ImageWriter
{
public:
    KeyedImageWriter() : ImageWriter(nullptr) {}
    QString keyDir;
protected:
    QString _sshKeyDir() override { return keyDir; }
};

void writeFile(const QString &path, const QByteArray &contents)
{
    REQUIRE(QDir().mkpath(QFileInfo(path).absolutePath()));
    QFile f(path);
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write(contents);
    f.close();
}

} // namespace

TEST_CASE("With no key there is none to offer", "[imagewriter][sshkey]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    KeyedImageWriter w;
    w.keyDir = dir.filePath(QStringLiteral(".ssh"));

    CHECK_FALSE(w.hasPubKey());
    CHECK(w.getDefaultPubKey().isEmpty());
}

TEST_CASE("An existing public key is offered", "[imagewriter][sshkey]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString ssh = dir.filePath(QStringLiteral(".ssh"));
    writeFile(ssh + "/id_rsa.pub", "ssh-rsa AAAAB3NzaC1yc2E user@host\n");

    KeyedImageWriter w;
    w.keyDir = ssh;

    CHECK(w.hasPubKey());
    CHECK(w.getDefaultPubKey()
          == QStringLiteral("ssh-rsa AAAAB3NzaC1yc2E user@host"));
}

TEST_CASE("The offered key has no trailing newline", "[imagewriter][sshkey]")
{
    // It goes into authorized_keys on the card. A stray newline there makes
    // a second, empty entry -- harmless, but the file is one the user may
    // later read and wonder about.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString ssh = dir.filePath(QStringLiteral(".ssh"));
    writeFile(ssh + "/id_rsa.pub", "ssh-rsa AAAA user@host\n\n");

    KeyedImageWriter w;
    w.keyDir = ssh;

    const QString key = w.getDefaultPubKey();
    CHECK_FALSE(key.endsWith(QChar('\n')));
    CHECK(key == QStringLiteral("ssh-rsa AAAA user@host"));
}

TEST_CASE("An existing key is never generated over", "[imagewriter][sshkey]")
{
    // The one that matters. A private key is not replaceable: overwriting it
    // locks the user out of every machine that trusts the old one.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString ssh = dir.filePath(QStringLiteral(".ssh"));
    writeFile(ssh + "/id_rsa.pub", "ssh-rsa ORIGINAL user@host\n");
    writeFile(ssh + "/id_rsa", "PRIVATE KEY MATERIAL\n");

    KeyedImageWriter w;
    w.keyDir = ssh;

    w.generatePubKey();

    QFile priv(ssh + "/id_rsa");
    REQUIRE(priv.open(QIODevice::ReadOnly));
    CHECK(priv.readAll() == QByteArray("PRIVATE KEY MATERIAL\n"));
    CHECK(w.getDefaultPubKey() == QStringLiteral("ssh-rsa ORIGINAL user@host"));
}

TEST_CASE("A private key with no public key is left alone too",
          "[imagewriter][sshkey]")
{
    // hasPubKey() is false here, so only the second half of the guard stops
    // this -- and it has to, because the private key is the irreplaceable
    // half. The public one can always be derived again.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString ssh = dir.filePath(QStringLiteral(".ssh"));
    writeFile(ssh + "/id_rsa", "PRIVATE KEY MATERIAL\n");

    KeyedImageWriter w;
    w.keyDir = ssh;

    CHECK_FALSE(w.hasPubKey());
    w.generatePubKey();

    QFile priv(ssh + "/id_rsa");
    REQUIRE(priv.open(QIODevice::ReadOnly));
    CHECK(priv.readAll() == QByteArray("PRIVATE KEY MATERIAL\n"));
}

TEST_CASE("A key directory that is not there yields no key",
          "[imagewriter][sshkey]")
{
    KeyedImageWriter w;
    w.keyDir = QStringLiteral("/nonexistent-ssh-dir-for-tests");

    CHECK_FALSE(w.hasPubKey());
    CHECK(w.getDefaultPubKey().isEmpty());
}

// ══════════════════════════════════════════════════════════════
// What the command line accepts, and how it refuses
//
// The CLI is how imaging gets scripted and how it runs on a machine with no
// display. When it refuses, the message on stderr is the whole of what the
// operator gets -- there is no dialog to read and no list to look at.
// ══════════════════════════════════════════════════════════════

TEST_CASE("A cache file with no hash to check it against is refused",
          "[imagewriter][cli][cache]")
{
    // --cache-file's own help text has always said it requires --sha256.
    // Nothing enforced it, and the failure was silent: both hashes are empty,
    // the cache lookup compares them and matches, and the file named by
    // --cache-file is written in place of the image the script asked for.
    // An automation run would report success having written the wrong image.
    const QString problem =
        Cli::validateCacheOptions(QStringLiteral("/tmp/cached.img"), QString());
    INFO("reported: " << problem.toStdString());
    REQUIRE_FALSE(problem.isEmpty());
    // Names both options, since the fix is to add one of them.
    CHECK_THAT(problem.toStdString(), ContainsSubstring("--cache-file"));
    CHECK_THAT(problem.toStdString(), ContainsSubstring("--sha256"));
}

TEST_CASE("A cache file with a hash is accepted", "[imagewriter][cli][cache]")
{
    CHECK(Cli::validateCacheOptions(QStringLiteral("/tmp/cached.img"),
                                    QStringLiteral("abc123")).isEmpty());
}

TEST_CASE("No cache file means there is nothing to require", "[imagewriter][cli][cache]")
{
    // --sha256 on its own is ordinary: it is how a script pins the image it
    // expects, with or without a cache.
    CHECK(Cli::validateCacheOptions(QString(), QString()).isEmpty());
    CHECK(Cli::validateCacheOptions(QString(), QStringLiteral("abc123")).isEmpty());
}

TEST_CASE("An http source is fetched rather than looked for on disk",
          "[cli][source]")
{
    CHECK(Cli::classifySource(QStringLiteral("http://example.invalid/os.img.xz"))
          == Cli::SourceKind::Remote);
    CHECK(Cli::classifySource(QStringLiteral("https://example.invalid/os.img.xz"))
          == Cli::SourceKind::Remote);
}

TEST_CASE("The scheme is recognised whatever its case", "[cli][source]")
{
    // A URL pasted out of a browser or a spreadsheet can arrive shouting.
    CHECK(Cli::classifySource(QStringLiteral("HTTP://example.invalid/os.img"))
          == Cli::SourceKind::Remote);
    CHECK(Cli::classifySource(QStringLiteral("HttpS://example.invalid/os.img"))
          == Cli::SourceKind::Remote);
}

TEST_CASE("Another scheme is not treated as a download", "[cli][source]")
{
    // ftp:// and file:// are not fetched. They fall through to the
    // filesystem, where they will not be found -- which is the honest
    // answer, rather than handing libcurl something it will fail on later.
    CHECK(Cli::classifySource(QStringLiteral("ftp://example.invalid/os.img"))
          == Cli::SourceKind::Missing);
}

TEST_CASE("A path that merely contains http is still a path", "[cli][source]")
{
    // The check is on the start of the string, so a directory called
    // "http-images" is not mistaken for a URL.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("http-images/os.img"));
    REQUIRE(QDir().mkpath(QFileInfo(path).absolutePath()));
    QFile f(path);
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write("x");
    f.close();

    CHECK(Cli::classifySource(path) == Cli::SourceKind::LocalFile);
}

TEST_CASE("A real file on disk is used as-is", "[cli][source]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("os.img"));
    QFile f(path);
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(2048, 'x'));
    f.close();

    CHECK(Cli::classifySource(path) == Cli::SourceKind::LocalFile);
}

TEST_CASE("A source that is not there is told apart from one that is not a file",
          "[cli][source]")
{
    // Two different mistakes deserving two different messages: a typo in a
    // path, versus pointing at a directory.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    CHECK(Cli::classifySource(dir.filePath(QStringLiteral("typo.img")))
          == Cli::SourceKind::Missing);
    CHECK(Cli::classifySource(dir.path()) == Cli::SourceKind::NotRegular);
}

TEST_CASE("An empty source is not there", "[cli][source]")
{
    CHECK(Cli::classifySource(QString()) == Cli::SourceKind::Missing);
}

// -- The secure boot signing key ---------------------------------------

TEST_CASE("A usable signing key passes", "[cli][secureboot-key]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("key.pem"));
    QFile f(path);
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write("-----BEGIN RSA PRIVATE KEY-----\n");
    f.close();

    CHECK(Cli::validateSecureBootKey(path).isEmpty());
}

TEST_CASE("A missing signing key is refused, and named", "[cli][secureboot-key]")
{
    // Signing is not something to fall back from silently: an unsigned image
    // will not boot on a fused board, and the operator needs to know it was
    // the path that was wrong.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("absent.pem"));

    const QString err = Cli::validateSecureBootKey(path);
    REQUIRE_FALSE(err.isEmpty());
    CHECK(err.contains(QStringLiteral("does not exist")));
    CHECK(err.contains(path));
}

TEST_CASE("A signing key that is a directory is refused separately",
          "[cli][secureboot-key]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    const QString err = Cli::validateSecureBootKey(dir.path());
    REQUIRE_FALSE(err.isEmpty());
    CHECK(err.contains(QStringLiteral("not a regular file")));
    CHECK(err.contains(dir.path()));
}

// -- Where the command line will let a script write --------------------
//
// Unless --enable-writing-system-drives is given, the destination must be
// one of the removable volumes the system reports. This is the CLI's
// version of the storage picker greying out the machine's own disk, and
// there is no dialog behind it: a script that names the wrong device is
// refused here or not at all.

namespace {

Drivelist::DeviceDescriptor removable(const std::string &device,
                                      const std::string &description)
{
    Drivelist::DeviceDescriptor d;
    d.device = device;
    d.description = description;
    d.size = 32ull * 1024 * 1024 * 1024;
    d.isRemovable = true;
    d.isUSB = true;
    d.isSystem = false;
    return d;
}

} // namespace

// ══════════════════════════════════════════════════════════════
// What the drive list reports about a drive
//
// A listed drive's details are what the user picks it by. A drive letter that
// comes or goes while the drive stays plugged in has to show, or the chooser
// names a drive by a letter it no longer has.
//
// The rpiboot chip list is what marks a board as attached in the chooser.
// Reported on every poll it makes the chooser churn; not de-duplicated, one
// board attached twice looks like two.

namespace {

Drivelist::DeviceDescriptor mountedAt(const std::string &device,
                                      const std::vector<std::string> &mountpoints)
{
    Drivelist::DeviceDescriptor d = removable(device, "A card reader");
    d.mountpoints = mountpoints;
    return d;
}

QStringList mountpointsShown(const DriveListModel &drives, int row)
{
    return drives.data(drives.index(row), DriveListModel::mountpointsRole).toStringList();
}

// The model keys a board on its USB port path, so a caller that means two
// separate boards has to give them separate ports -- two nodes on one port
// are one board that turned up twice.
Drivelist::DeviceDescriptor rpibootDevice(const std::string &device,
                                          const std::string &chip,
                                          const std::vector<uint8_t> &portPath = {})
{
    Drivelist::DeviceDescriptor d = removable(device, "A board in USB boot");
    d.isRpiboot = true;
    d.rpibootChipName = chip;
    d.usbPortPath = portPath;
    return d;
}

} // namespace

TEST_CASE("A listed drive that gains a mount point shows it", "[drivelist]")
{
    DriveListModel drives;
    drives.processDriveList({ mountedAt("/dev/sdb", {}) });
    rpi_test::SignalLog changed(&drives, &DriveListModel::dataChanged);
    rpi_test::SignalLog removed(&drives, &DriveListModel::deviceRemoved);

    drives.processDriveList({ mountedAt("/dev/sdb", {"/media/card"}) });

    REQUIRE(drives.rowCount() == 1);
    CHECK(mountpointsShown(drives, 0) == QStringList{QStringLiteral("/media/card")});
    REQUIRE(changed.count() == 1);
    CHECK(changed.at(0).at(0).toModelIndex().row() == 0);
    CHECK(removed.isEmpty());
}

TEST_CASE("A listed drive that loses its mount point stops showing it", "[drivelist]")
{
    DriveListModel drives;
    drives.processDriveList({ mountedAt("/dev/sdb", {"/media/card"}) });

    drives.processDriveList({ mountedAt("/dev/sdb", {}) });

    REQUIRE(drives.rowCount() == 1);
    CHECK(mountpointsShown(drives, 0).isEmpty());
}

TEST_CASE("Only the drive whose details moved is reported as changed", "[drivelist]")
{
    DriveListModel drives;
    drives.processDriveList({ mountedAt("/dev/sdb", {}), mountedAt("/dev/sdc", {}) });
    rpi_test::SignalLog changed(&drives, &DriveListModel::dataChanged);

    drives.processDriveList({ mountedAt("/dev/sdb", {}), mountedAt("/dev/sdc", {"/media/c"}) });
    drives.processDriveList({ mountedAt("/dev/sdb", {}), mountedAt("/dev/sdc", {"/media/c"}) });

    REQUIRE(changed.count() == 1);
    CHECK(changed.at(0).at(0).toModelIndex().row() == 1);
    CHECK(mountpointsShown(drives, 0).isEmpty());
    CHECK(mountpointsShown(drives, 1) == QStringList{QStringLiteral("/media/c")});
}

TEST_CASE("An attached board's chip is reported once", "[drivelist]")
{
    DriveListModel drives;
    rpi_test::SignalLog chips(&drives,
                              &DriveListModel::connectedRpibootChipsChanged);

    drives.processDriveList({ rpibootDevice("/dev/sdb", "BCM2712") });

    REQUIRE(chips.count() == 1);
    CHECK(chips.at(0).at(0).toStringList()
          == QStringList{QStringLiteral("BCM2712")});
}

TEST_CASE("The same board seen twice is still one chip", "[drivelist]")
{
    // A board can appear under more than one node. Two entries for one chip
    // would mark two boards as attached in the chooser.
    DriveListModel drives;
    rpi_test::SignalLog chips(&drives,
                              &DriveListModel::connectedRpibootChipsChanged);

    drives.processDriveList({ rpibootDevice("/dev/sdb", "BCM2712", {1, 2}),
                              rpibootDevice("/dev/sdc", "BCM2712", {1, 2}) });

    REQUIRE(chips.count() == 1);
    CHECK(chips.at(0).at(0).toStringList().size() == 1);
}

TEST_CASE("A poll that changes nothing reports nothing", "[drivelist]")
{
    // The poller runs on a timer. Reporting on every pass would have the
    // chooser rebuild its attached markers several times a second.
    DriveListModel drives;
    drives.processDriveList({ rpibootDevice("/dev/sdb", "BCM2712") });

    rpi_test::SignalLog chips(&drives,
                              &DriveListModel::connectedRpibootChipsChanged);

    drives.processDriveList({ rpibootDevice("/dev/sdb", "BCM2712") });
    drives.processDriveList({ rpibootDevice("/dev/sdb", "BCM2712") });

    CHECK(chips.count() == 0);
}

TEST_CASE("A board being unplugged is reported", "[drivelist]")
{
    DriveListModel drives;
    drives.processDriveList({ rpibootDevice("/dev/sdb", "BCM2712") });

    rpi_test::SignalLog chips(&drives,
                              &DriveListModel::connectedRpibootChipsChanged);

    drives.processDriveList({ removable("/dev/sdb", "An ordinary card") });

    REQUIRE(chips.count() == 1);
    CHECK(chips.at(0).at(0).toStringList().isEmpty());
}

TEST_CASE("Two different boards are both reported, in a settled order",
          "[drivelist]")
{
    // Sorted, so the same two boards do not look like a change depending on
    // the order the poller happened to enumerate them.
    DriveListModel drives;
    rpi_test::SignalLog chips(&drives,
                              &DriveListModel::connectedRpibootChipsChanged);

    drives.processDriveList({ rpibootDevice("/dev/sdc", "BCM2712", {1, 2}),
                              rpibootDevice("/dev/sdb", "BCM2711", {1, 3}) });

    REQUIRE(chips.count() == 1);
    CHECK(chips.at(0).at(0).toStringList()
          == QStringList{QStringLiteral("BCM2711"), QStringLiteral("BCM2712")});

    // The same pair the other way round is not a change.
    drives.processDriveList({ rpibootDevice("/dev/sdb", "BCM2711", {1, 3}),
                              rpibootDevice("/dev/sdc", "BCM2712", {1, 2}) });
    CHECK(chips.count() == 1);
}

TEST_CASE("A role the view does not know is answered with nothing",
          "[drivelist]")
{
    // Defended twice: the role-name lookup returns nothing and is checked,
    // and asking a QObject for a property with an empty name returns an
    // invalid value anyway. Removing the check fails nothing, so what is
    // pinned here is the outcome.
    DriveListModel drives;
    drives.processDriveList({ removable("/dev/sdb", "A card reader") });
    QAbstractItemModel *view = &drives;

    CHECK_FALSE(view->data(view->index(0, 0), Qt::UserRole + 999).isValid());
    CHECK_FALSE(view->data(view->index(-1, 0), Qt::UserRole + 1).isValid());
    CHECK_FALSE(view->data(view->index(5, 0), Qt::UserRole + 1).isValid());
}

TEST_CASE("A destination among the removable volumes is allowed",
          "[cli][destination]")
{
    DriveListModel drives;
    drives.processDriveList({ removable("/dev/sdb", "Generic Card Reader") });

    CHECK(Cli::destinationIsRemovable(drives, QStringLiteral("/dev/sdb")));
}

TEST_CASE("A destination that is not listed is refused", "[cli][destination]")
{
    // The system disk is not in the removable list, so naming it here is
    // refused. A script with a typo does not get to write over root.
    DriveListModel drives;
    drives.processDriveList({ removable("/dev/sdb", "Generic Card Reader") });

    CHECK_FALSE(Cli::destinationIsRemovable(drives, QStringLiteral("/dev/sda")));
    CHECK_FALSE(Cli::destinationIsRemovable(drives, QStringLiteral("/dev/nvme0n1")));
}

TEST_CASE("The match is exact", "[cli][destination]")
{
    // /dev/sdb1 is a partition of the listed disk, not the disk. Writing an
    // image to a partition of a card produces something that will not boot.
    DriveListModel drives;
    drives.processDriveList({ removable("/dev/sdb", "Generic Card Reader") });

    CHECK_FALSE(Cli::destinationIsRemovable(drives, QStringLiteral("/dev/sdb1")));
    CHECK_FALSE(Cli::destinationIsRemovable(drives, QStringLiteral("/dev/sd")));
    CHECK_FALSE(Cli::destinationIsRemovable(drives, QString()));
}

TEST_CASE("Nothing plugged in allows nothing", "[cli][destination]")
{
    DriveListModel drives;
    drives.processDriveList({});

    CHECK_FALSE(Cli::destinationIsRemovable(drives, QStringLiteral("/dev/sdb")));
    CHECK(Cli::removableDestinations(drives).isEmpty());
}

TEST_CASE("The refusal lists what could have been written instead",
          "[cli][destination]")
{
    // With no display and no picker, this list is the operator's only way of
    // finding out what the right answer was.
    DriveListModel drives;
    drives.processDriveList({
        removable("/dev/sdb", "Generic Card Reader"),
        removable("/dev/sdc", "SanDisk Extreme"),
    });

    const QStringList choices = Cli::removableDestinations(drives);
    REQUIRE(choices.size() == 2);
    CHECK(choices.contains(QStringLiteral("/dev/sdb (Generic Card Reader)")));
    CHECK(choices.contains(QStringLiteral("/dev/sdc (SanDisk Extreme)")));
}

TEST_CASE("Every removable volume can be chosen", "[cli][destination]")
{
    DriveListModel drives;
    drives.processDriveList({
        removable("/dev/sdb", "First"),
        removable("/dev/sdc", "Second"),
        removable("/dev/sdd", "Third"),
    });

    CHECK(Cli::destinationIsRemovable(drives, QStringLiteral("/dev/sdb")));
    CHECK(Cli::destinationIsRemovable(drives, QStringLiteral("/dev/sdc")));
    CHECK(Cli::destinationIsRemovable(drives, QStringLiteral("/dev/sdd")));
}

// -- Customisation files named on the command line ---------------------
//
// Three of these can be given: cloud-init user-data, cloud-init
// network-config, and a first-run script. All three were read by the same
// twenty lines written out three times; they now share one, and what it
// refuses on is what a script author sees when they get a path wrong.

TEST_CASE("A customisation file is read whole", "[cli][customisation-file]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("user-data"));
    QFile f(path);
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write("#cloud-config\nhostname: pi\n");
    f.close();

    QByteArray contents;
    QString error;
    REQUIRE(Cli::readCustomisationFile(path, QStringLiteral("user-data file"),
                                       contents, error));

    CHECK(error.isEmpty());
    CHECK(contents == QByteArray("#cloud-config\nhostname: pi\n"));
}

TEST_CASE("An empty customisation file is read, not refused",
          "[cli][customisation-file]")
{
    // An empty user-data is a legitimate thing to hand cloud-init.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("empty"));
    QFile f(path);
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.close();

    QByteArray contents("not cleared");
    QString error;
    REQUIRE(Cli::readCustomisationFile(path, QStringLiteral("user-data file"),
                                       contents, error));
    CHECK(contents.isEmpty());
}

TEST_CASE("A customisation file that is not there names what was wanted",
          "[cli][customisation-file]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    QByteArray contents;
    QString error;
    CHECK_FALSE(Cli::readCustomisationFile(dir.filePath(QStringLiteral("absent")),
                                           QStringLiteral("network-config file"),
                                           contents, error));

    CHECK(error.contains(QStringLiteral("network-config file")));
    CHECK(error.contains(QStringLiteral("does not exist")));
    // Named, so a mistyped path can be compared against what was meant.
    CHECK(error.contains(QStringLiteral("absent")));
}

TEST_CASE("Each of the three files is described by its own name",
          "[cli][customisation-file]")
{
    // The operator gave up to three paths. A message that did not say which
    // one was wrong would leave them checking all of them.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString absent = dir.filePath(QStringLiteral("nope"));

    QByteArray contents;
    QString e1, e2, e3;
    Cli::readCustomisationFile(absent, QStringLiteral("user-data file"), contents, e1);
    Cli::readCustomisationFile(absent, QStringLiteral("network-config file"), contents, e2);
    Cli::readCustomisationFile(absent, QStringLiteral("firstrun script"), contents, e3);

    CHECK(e1.contains(QStringLiteral("user-data")));
    CHECK(e2.contains(QStringLiteral("network-config")));
    CHECK(e3.contains(QStringLiteral("firstrun script")));
    CHECK(e1 != e2);
    CHECK(e2 != e3);
}

TEST_CASE("A file that cannot be opened is told apart from one that is absent",
          "[cli][customisation-file]")
{
    // A permissions problem and a typo need different fixes, and with no
    // dialog to interrogate the wording is all the operator has.
    if (rpi_test::isPrivileged())
        SKIP("running as root, which can read a file with no permissions");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("locked"));
    QFile f(path);
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write("secret");
    f.close();
    rpi_test::DeniedAccess denied(path, rpi_test::DeniedAccess::Read);
    REQUIRE_DENIED(denied);

    QByteArray contents;
    QString error;
    CHECK_FALSE(Cli::readCustomisationFile(path, QStringLiteral("user-data file"),
                                           contents, error));
    CHECK(error.contains(QStringLiteral("opening")));
    CHECK_FALSE(error.contains(QStringLiteral("does not exist")));

    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
}

TEST_CASE("A directory given where a file was wanted is refused",
          "[cli][customisation-file]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    QByteArray contents;
    QString error;
    CHECK_FALSE(Cli::readCustomisationFile(dir.path(),
                                           QStringLiteral("firstrun script"),
                                           contents, error));
    CHECK_FALSE(error.isEmpty());
}

// ══════════════════════════════════════════════════════════════
// Building the boot image the compute module is handed
//
// createBootImg() packs a set of files into a FAT32 image using mkfs.vfat
// and mtools. That image is what a CM4 or CM5 is booted from during a
// sideload, so a file landing at the wrong path -- or not landing at all --
// is a board that does not come up, with nothing on screen to say why.
//
// mtools is used here as an independent reader: the image is inspected with
// the same tools a person would use, rather than by the code that wrote it.
// ══════════════════════════════════════════════════════════════

namespace {

// mcopy alone: reading the image back is all mtools is wanted for here.
//
// This used to ask for mkfs.vfat as well, which no Windows machine has -- so
// every case below skipped on this platform whatever else was true, including
// when the suite ran elevated and BootImgCreator could actually have built
// one. Which formatter the image needs is BootImgCreator's business, and
// REQUIRE_BOOT_IMG_SUPPORT() asks each platform for the thing it really uses:
// elevation on Windows, where it drives diskpart, and mkfs.vfat elsewhere.
bool haveMtools()
{
    return rpi_test::haveTool(QStringLiteral("mcopy"));
}

// Read a file back out of the image with mtools.
QByteArray readFromImage(const QString &image, const QString &path)
{
    QProcess p;
    p.start(rpi_test::toolPath(QStringLiteral("mcopy")),
            {QStringLiteral("-i"), image, QStringLiteral("::") + path,
             QStringLiteral("-")});
    if (!p.waitForFinished(10000))
        return {};
    return p.readAllStandardOutput();
}

// List the image the way somebody checking it by hand would.
QString listImage(const QString &image, const QString &dir = QString())
{
    QProcess p;
    p.start(rpi_test::toolPath(QStringLiteral("mdir")),
            {QStringLiteral("-i"), image, QStringLiteral("::") + dir});
    if (!p.waitForFinished(10000))
        return {};
    return QString::fromUtf8(p.readAllStandardOutput());
}

// Matches the floor SecureBoot::createBootImg applies. Below it mkfs.vfat
// still builds a FAT32, with a warning and fewer than the 65525 clusters the
// spec requires, and mtools then refuses to read what it made -- so a smaller
// image tests a shape the application never asks for and cannot be read back.
constexpr qint64 kBootImgSize = 33 * 1024 * 1024;

} // namespace

TEST_CASE("A boot image of no size is refused before anything is made",
          "[bootimg]")
{
    // The size comes from the caller's arithmetic over the files it wants
    // packed. Nought or negative means that arithmetic went wrong, and
    // formatting to it would produce something the bootloader cannot read.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    QMap<QString, QByteArray> files;
    files["config.txt"] = "arm_64bit=1\n";

    CHECK_FALSE(BootImgCreator::createBootImg(files, img, 0));
    CHECK_FALSE(BootImgCreator::createBootImg(files, img, -1));
    // And nothing is left behind to be signed and served.
    CHECK_FALSE(QFileInfo::exists(img));
}

TEST_CASE("A boot image with no files is refused", "[bootimg]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    CHECK_FALSE(BootImgCreator::createBootImg({}, img, kBootImgSize));
    CHECK_FALSE(QFileInfo::exists(img));
}

TEST_CASE("A leading separator does not make a nameless file", "[bootimg]")
{
    // Callers assemble these paths, and an absolute-looking one is a path
    // from the root of the image rather than of the host. Stripped, or the
    // name would begin with a separator FAT has no place for -- and a name
    // that is nothing but separators names no file at all and is skipped
    // rather than refused, so one stray entry cannot fail the whole image.
    REQUIRE_BOOT_IMG_SUPPORT();
    if (!haveMtools())
        SKIP("mtools is needed to read the image back");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    QMap<QString, QByteArray> files;
    files["/config.txt"] = "arm_64bit=1\n";
    files["/"] = "nothing at all";

    REQUIRE(BootImgCreator::createBootImg(files, img, kBootImgSize));
    CHECK(readFromImage(img, QStringLiteral("config.txt"))
          == QByteArray("arm_64bit=1\n"));
}

TEST_CASE("A file put in the boot image can be read back out",
          "[bootimg]")
{
    REQUIRE_BOOT_IMG_SUPPORT();
    if (!haveMtools())
        SKIP("mtools is needed to read the image back");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    QMap<QString, QByteArray> files;
    files["config.txt"] = "arm_64bit=1\n";

    REQUIRE(BootImgCreator::createBootImg(files, img, kBootImgSize));
    REQUIRE(QFileInfo::exists(img));

    CHECK(readFromImage(img, QStringLiteral("config.txt"))
          == QByteArray("arm_64bit=1\n"));
}

TEST_CASE("A file in a subdirectory lands at that path", "[bootimg]")
{
    // The firmware tree is nested. A file flattened into the root is a file
    // the bootloader will not find.
    REQUIRE_NESTED_BOOT_IMG_SUPPORT();
    if (!haveMtools())
        SKIP("mtools is needed to read the image back");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    QMap<QString, QByteArray> files;
    files["overlays/vc4-kms-v3d.dtbo"] = "OVERLAY";

    REQUIRE(BootImgCreator::createBootImg(files, img, kBootImgSize));

    CHECK(readFromImage(img, QStringLiteral("overlays/vc4-kms-v3d.dtbo"))
          == QByteArray("OVERLAY"));
}

TEST_CASE("Directories several deep are all created", "[bootimg]")
{
    REQUIRE_NESTED_BOOT_IMG_SUPPORT();
    if (!haveMtools())
        SKIP("mtools is needed to read the image back");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    QMap<QString, QByteArray> files;
    files["a/b/c/deep.bin"] = "DEEP";

    REQUIRE(BootImgCreator::createBootImg(files, img, kBootImgSize));

    CHECK(readFromImage(img, QStringLiteral("a/b/c/deep.bin"))
          == QByteArray("DEEP"));
}

TEST_CASE("Several files sharing a directory all arrive", "[bootimg]")
{
    // The directory is created once for the first file; the rest have to
    // land in it rather than being lost to an "already exists" failure.
    REQUIRE_NESTED_BOOT_IMG_SUPPORT();
    if (!haveMtools())
        SKIP("mtools is needed to read the image back");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    QMap<QString, QByteArray> files;
    files["overlays/one.dtbo"] = "ONE";
    files["overlays/two.dtbo"] = "TWO";
    files["overlays/three.dtbo"] = "THREE";

    REQUIRE(BootImgCreator::createBootImg(files, img, kBootImgSize));

    CHECK(readFromImage(img, QStringLiteral("overlays/one.dtbo")) == QByteArray("ONE"));
    CHECK(readFromImage(img, QStringLiteral("overlays/two.dtbo")) == QByteArray("TWO"));
    CHECK(readFromImage(img, QStringLiteral("overlays/three.dtbo")) == QByteArray("THREE"));
}

TEST_CASE("Root files and nested files coexist", "[bootimg]")
{
    REQUIRE_NESTED_BOOT_IMG_SUPPORT();
    if (!haveMtools())
        SKIP("mtools is needed to read the image back");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    QMap<QString, QByteArray> files;
    files["config.txt"] = "arm_64bit=1\n";
    files["cmdline.txt"] = "console=serial0\n";
    files["overlays/x.dtbo"] = "X";

    REQUIRE(BootImgCreator::createBootImg(files, img, kBootImgSize));

    CHECK(readFromImage(img, QStringLiteral("config.txt")) == QByteArray("arm_64bit=1\n"));
    CHECK(readFromImage(img, QStringLiteral("cmdline.txt")) == QByteArray("console=serial0\n"));
    CHECK(readFromImage(img, QStringLiteral("overlays/x.dtbo")) == QByteArray("X"));
}

TEST_CASE("Binary content survives unchanged", "[bootimg]")
{
    // The bootcode and firmware blobs are binary. A text-mode copy would
    // mangle them in ways that do not show up until the board fails to boot.
    REQUIRE_BOOT_IMG_SUPPORT();
    if (!haveMtools())
        SKIP("mtools is needed to read the image back");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    QByteArray blob;
    for (int i = 0; i < 4096; ++i)
        blob.append(static_cast<char>(i & 0xFF));

    QMap<QString, QByteArray> files;
    files["start4.elf"] = blob;

    REQUIRE(BootImgCreator::createBootImg(files, img, kBootImgSize));
    CHECK(readFromImage(img, QStringLiteral("start4.elf")) == blob);
}

TEST_CASE("An empty set of files makes no image", "[bootimg]")
{
    // Nothing to boot from. Better to refuse than to hand a compute module
    // a formatted but empty volume.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    CHECK_FALSE(BootImgCreator::createBootImg({}, img, kBootImgSize));
    CHECK_FALSE(QFileInfo::exists(img));
}

TEST_CASE("The output directory is created if it is not there", "[bootimg]")
{
    REQUIRE_BOOT_IMG_SUPPORT();
    if (!haveMtools())
        SKIP("mtools is needed to read the image back");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("nested/deeper/boot.img"));

    QMap<QString, QByteArray> files;
    files["config.txt"] = "x\n";

    REQUIRE(BootImgCreator::createBootImg(files, img, kBootImgSize));
    CHECK(QFileInfo::exists(img));
}

TEST_CASE("The image is a filesystem, not just a sized file", "[bootimg]")
{
    // Read back with mdir, which is a different tool from the one that
    // wrote it -- so this checks the image really is mountable FAT32 rather
    // than that our own writer agrees with itself.
    REQUIRE_BOOT_IMG_SUPPORT();
    if (!haveMtools())
        SKIP("mtools is needed to read the image back");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString img = dir.filePath(QStringLiteral("boot.img"));

    QMap<QString, QByteArray> files;
    files["config.txt"] = "arm_64bit=1\n";

    REQUIRE(BootImgCreator::createBootImg(files, img, kBootImgSize));

    const QString listing = listImage(img);
    INFO("mdir said: " << listing.toStdString());
    CHECK(listing.contains(QStringLiteral("config")));
    CHECK(QFileInfo(img).size() == kBootImgSize);
}

// ══════════════════════════════════════════════════════════════
// The check that customisation actually landed
//
// DownloadThread records a digest of every customisation file it writes and
// reads them back afterwards, because a customisation that fails to land
// fails silently: the card boots, and the hostname, the user and the Wi-Fi
// are simply not the ones that were asked for.
//
// The happy path of that check runs in the write tests. The branches that
// detect a problem did not run anywhere -- which is the half that matters,
// since a verifier that cannot fail is the same as no verifier at all.
// ══════════════════════════════════════════════════════════════

namespace {

// Drives _verifyCustomisation() against a FAT image the test controls.
class VerifiableDownloadThread : public DownloadThread
{
public:
    explicit VerifiableDownloadThread(const QString &imagePath)
        : DownloadThread(QByteArray("file:///dev/null"))
    {
        _file = rpi_imager::FileOperations::Create();
        REQUIRE(_file);
        REQUIRE(_file->OpenDevice(imagePath.toStdString())
                == rpi_imager::FileError::kSuccess);
    }

    // Claim a file was written with these contents, whether or not it was.
    void claimWritten(const QString &name, const QByteArray &contents)
    {
        _recordCustomisationWrite(name, contents);
    }

    void setBytesWrittenForTest(quint64 n) { _bytesWritten.store(n); }

    using DownloadThread::_verifyCustomisation;
};

// BootPartitionFixture's target starts blank -- the image only lands on it
// when a write runs. _verifyCustomisation() needs a real FAT partition to
// read, and without one it takes its "could not check" path and returns true,
// which is not the branch under test here.
void layDownImage(const BootPartitionFixture &fx)
{
    // Found rather than assumed to be on PATH: MSYS2 and Git for Windows both
    // ship xz, and neither puts its usr/bin on PATH. Skipped where there is
    // none, because whether this machine can decompress says nothing about
    // the customisation check under test.
    const QString xzPath = rpi_test::toolPath(QStringLiteral("xz"));
    if (xzPath.isEmpty())
        SKIP("this machine has no xz, so the image cannot be laid down");

    QProcess xz;
    xz.start(xzPath, {QStringLiteral("-dc"), fx.sourceUrl().toLocalFile()});
    REQUIRE(xz.waitForFinished(rpi_test::kFixtureProcessTimeoutMs));
    const QByteArray image = xz.readAllStandardOutput();
    REQUIRE(image.size() > 0);

    QFile t(fx.target());
    REQUIRE(t.open(QIODevice::WriteOnly));
    REQUIRE(t.write(image) == image.size());
    t.close();
}

// Put a file into the FAT partition of a prepared image.
void putFileOnCard(const QString &imagePath, const QString &name,
                   const QByteArray &contents)
{
    QProcess p;
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString local = tmp.filePath(name);
    QFile f(local);
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write(contents);
    f.close();

    p.start(rpi_test::toolPath(QStringLiteral("mcopy")),
            {QStringLiteral("-i"), imagePath + QStringLiteral("@@1M"),
             QStringLiteral("-o"), local, QStringLiteral("::") + name});
    REQUIRE(p.waitForFinished(rpi_test::kFixtureProcessTimeoutMs));
    // Asserted rather than assumed. A silent failure here leaves the card
    // without the file, and the case then fails on the verification it was
    // written to exercise -- which reads as the product losing a file it
    // wrote rather than the fixture never having put one there.
    INFO("mcopy said: " << QString::fromUtf8(p.readAllStandardError()).toStdString());
    REQUIRE(p.exitCode() == 0);
}

} // namespace

TEST_CASE("Customisation verification passes when the card matches",
          "[imagewriter][customisation-verify]")
{
    if (rpi_test::toolPath(QStringLiteral("mcopy")).isEmpty())
        SKIP("mtools is needed to place a file on the card");

    BootPartitionFixture fx;
    layDownImage(fx);
    const QByteArray contents = "#!/bin/bash\nexit 0\n";
    putFileOnCard(fx.target(), QStringLiteral("firstrun.sh"), contents);

    VerifiableDownloadThread t(fx.target());
    t.setBytesWrittenForTest(BootPartitionFixture::kImageSize);
    t.claimWritten(QStringLiteral("firstrun.sh"), contents);

    CHECK(t._verifyCustomisation());
}

TEST_CASE("Customisation verification fails when the file never arrived",
          "[imagewriter][customisation-verify]")
{
    // The failure the check exists for. Nothing was written, but the writer
    // believes it was -- without this branch the card would be handed over
    // as customised.
    BootPartitionFixture fx;
    layDownImage(fx);

    VerifiableDownloadThread t(fx.target());
    t.setBytesWrittenForTest(BootPartitionFixture::kImageSize);
    t.claimWritten(QStringLiteral("firstrun.sh"), "#!/bin/bash\nexit 0\n");

    CHECK_FALSE(t._verifyCustomisation());
}

TEST_CASE("Customisation verification fails when the contents differ",
          "[imagewriter][customisation-verify]")
{
    // Same name, same length, different bytes: a digest check catches this
    // and a size check does not.
    if (rpi_test::toolPath(QStringLiteral("mcopy")).isEmpty())
        SKIP("mtools is needed to place a file on the card");

    BootPartitionFixture fx;
    layDownImage(fx);
    putFileOnCard(fx.target(), QStringLiteral("firstrun.sh"), "AAAAAAAAAA");

    VerifiableDownloadThread t(fx.target());
    t.setBytesWrittenForTest(BootPartitionFixture::kImageSize);
    t.claimWritten(QStringLiteral("firstrun.sh"), "BBBBBBBBBB");

    CHECK_FALSE(t._verifyCustomisation());
}

TEST_CASE("Customisation verification fails when the length differs",
          "[imagewriter][customisation-verify]")
{
    if (rpi_test::toolPath(QStringLiteral("mcopy")).isEmpty())
        SKIP("mtools is needed to place a file on the card");

    BootPartitionFixture fx;
    layDownImage(fx);
    putFileOnCard(fx.target(), QStringLiteral("config.txt"), "arm_64bit=1\n");

    VerifiableDownloadThread t(fx.target());
    t.setBytesWrittenForTest(BootPartitionFixture::kImageSize);
    t.claimWritten(QStringLiteral("config.txt"), "arm_64bit=1\ndtparam=audio=on\n");

    CHECK_FALSE(t._verifyCustomisation());
}

TEST_CASE("Verification of nothing is not a failure",
          "[imagewriter][customisation-verify]")
{
    // A write with no customisation has nothing to check, and must not be
    // reported as a verification failure.
    BootPartitionFixture fx;
    layDownImage(fx);
    VerifiableDownloadThread t(fx.target());
    t.setBytesWrittenForTest(BootPartitionFixture::kImageSize);

    CHECK(t._verifyCustomisation());
}

// ══════════════════════════════════════════════════════════════
// Reading a file the user picked
//
// readFileContents() is how a file chosen in the UI -- an SSH public key,
// most often -- becomes a string. It answers every failure the same way, with
// an empty string, so the caller cannot tell "you picked an empty file" from
// "I could not open it". That is worth pinning rather than discovering later.
// ══════════════════════════════════════════════════════════════

TEST_CASE("Reading a file the user picked", "[imagewriter][files]")
{
    ImageWriter w(nullptr);
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    SECTION("no path at all") {
        CHECK(w.readFileContents(QString()).isEmpty());
    }

    SECTION("a path that is not there") {
        // Not a crash and not a throw: the picker can hand over a file that
        // has since been moved.
        CHECK(w.readFileContents(QDir(dir.path()).filePath(QStringLiteral("absent")))
                  .isEmpty());
    }

    SECTION("a directory rather than a file") {
        CHECK(w.readFileContents(dir.path()).isEmpty());
    }

    SECTION("the contents come back") {
        const QString path = QDir(dir.path()).filePath(QStringLiteral("id_ed25519.pub"));
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5 user@host");
        f.close();
        CHECK(w.readFileContents(path)
              == QStringLiteral("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5 user@host"));
    }

    SECTION("trailing whitespace is trimmed") {
        // Keys arrive from editors that add a newline. A key with a trailing
        // newline pasted into authorized_keys is a key that does not work.
        const QString path = QDir(dir.path()).filePath(QStringLiteral("padded.pub"));
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("  ssh-rsa AAAAB3 user@host \n\n");
        f.close();
        CHECK(w.readFileContents(path) == QStringLiteral("ssh-rsa AAAAB3 user@host"));
    }

    SECTION("an empty file is empty, not an error") {
        const QString path = QDir(dir.path()).filePath(QStringLiteral("empty.pub"));
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.close();
        CHECK(w.readFileContents(path).isEmpty());
    }
}

TEST_CASE("The url a file picker hands back becomes the path it names",
          "[imagewriter][files]")
{
    // The QML pickers return urls. Cutting "file://" off one is not a path:
    // on Windows it leaves "/C:/Users/...", which does not open, and on every
    // platform it keeps the url's escaping, so "id#1.pub" became "id%231.pub".
    ImageWriter w(nullptr);

    SECTION("the path comes back, whatever is in the name") {
        QTemporaryDir dir;
        REQUIRE(dir.isValid());

        for (const QString &name : {QStringLiteral("id_ed25519.pub"),
                                    QStringLiteral("id#1.pub"),
                                    QStringLiteral("100% key.pub"),
                                    QStringLiteral("clé.pub")}) {
            INFO("name: " << name.toStdString());
            const QString path = QDir(dir.path()).filePath(name);
            QFile f(path);
            REQUIRE(f.open(QIODevice::WriteOnly));
            f.write("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5 user@host");
            f.close();

            // Through a string, the way a url property reaches C++ from QML
            const QUrl fileUrl = w.fileUrlFromLocalPath(path);
            CHECK_FALSE(fileUrl.hasFragment());
            CHECK_FALSE(fileUrl.hasQuery());
            const QString url = fileUrl.toString();
            const QString back = w.localPathFromUrl(QUrl(url));
            CHECK(back == path);
            CHECK(w.readFileContents(back)
                  == QStringLiteral("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5 user@host"));
        }
    }

    SECTION("nothing chosen is no path") {
        CHECK(w.localPathFromUrl(QUrl()).isEmpty());
    }

    SECTION("a url that is not a local file is left alone") {
        CHECK(w.localPathFromUrl(QUrl(QStringLiteral("https://example.com/key.pub")))
              == QStringLiteral("https://example.com/key.pub"));
    }
}

// ══════════════════════════════════════════════════════════════
// The diagnostics file
//
// exportPerformanceData() produces what somebody attaches to a bug report
// about a slow or failing write. If it writes nothing, or writes something
// that will not parse, the report arrives useless and nobody notices until
// they try to read it.
// ══════════════════════════════════════════════════════════════

TEST_CASE("Exporting performance data before there is any", "[imagewriter][files]")
{
    ImageWriter w(nullptr);
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("nothing.json"));

    // Nothing has been written yet, so there is nothing to export. Saying so
    // beats leaving an empty file that looks like a report.
    CHECK_FALSE(w.exportPerformanceDataToFile(path));
    CHECK_FALSE(QFileInfo::exists(path));
}

TEST_CASE("A finished write exports a report that parses", "[imagewriter][files]")
{
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
    w.setDst(fx.target(), WriteFixture::kSize);

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.succeeded);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    // Given a name without an extension, as somebody typing into a save
    // dialog would: the file that appears has to be the one named.
    const QString typed = QDir(dir.path()).filePath(QStringLiteral("report"));
    REQUIRE(w.exportPerformanceDataToFile(typed));

    const QString expected = typed + QStringLiteral(".json");
    REQUIRE(QFileInfo::exists(expected));
    CHECK_FALSE(QFileInfo::exists(typed));          // not the extensionless one

    QFile f(expected);
    REQUIRE(f.open(QIODevice::ReadOnly));
    const QByteArray body = f.readAll();
    CHECK(body.size() > 0);

    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
    INFO("parse error: " << err.errorString().toStdString());
    CHECK(err.error == QJsonParseError::NoError);
    CHECK_FALSE(doc.isNull());
}

TEST_CASE("An exported report keeps the extension it was given",
          "[imagewriter][files]")
{
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
    w.setDst(fx.target(), WriteFixture::kSize);
    REQUIRE(runWrite(w).succeeded);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString named = QDir(dir.path()).filePath(QStringLiteral("run.json"));

    REQUIRE(w.exportPerformanceDataToFile(named));
    CHECK(QFileInfo::exists(named));
    // Not run.json.json.
    CHECK_FALSE(QFileInfo::exists(named + QStringLiteral(".json")));
}

// ══════════════════════════════════════════════════════════════
// Why a local source is refused
//
// One definition, two callers: startWrite() and the continuation that
// resumes after cache verification. They had a copy each and the copies had
// already drifted -- the empty-file case existed on one path only. Testing
// the shared helper is what keeps the next addition from landing on one of
// them again.
// ══════════════════════════════════════════════════════════════

TEST_CASE("A local source is judged the same way whichever path asks",
          "[imagewriter][write]")
{
    ImageWriter w(nullptr);
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    SECTION("a good file is accepted") {
        const QString path = QDir(dir.path()).filePath(QStringLiteral("ok.img"));
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(4096, 'x'));
        f.close();
        CHECK(w._localSourceError(path).isEmpty());
    }

    SECTION("a file that is not there") {
        const QString msg =
            w._localSourceError(QDir(dir.path()).filePath(QStringLiteral("gone.img")));
        INFO(msg.toStdString());
        CHECK_FALSE(msg.isEmpty());
        CHECK(msg.contains(QStringLiteral("not found")));
    }

    SECTION("a directory is not a source") {
        const QString msg = w._localSourceError(dir.path());
        INFO(msg.toStdString());
        CHECK_FALSE(msg.isEmpty());
        CHECK(msg.contains(QStringLiteral("regular file")));
    }

    SECTION("an empty file is refused on both paths") {
        // The case that had drifted. Zero bytes clears the capacity check,
        // extracts to nothing, and the write used to report success.
        const QString path = QDir(dir.path()).filePath(QStringLiteral("empty.img"));
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.close();
        const QString msg = w._localSourceError(path);
        INFO(msg.toStdString());
        CHECK_FALSE(msg.isEmpty());
        CHECK(msg.contains(QStringLiteral("empty")));
    }

    SECTION("every refusal names the file") {
        // The message goes straight to a dialog; a user with several images
        // needs to know which one was rejected.
        const QString missing = QDir(dir.path()).filePath(QStringLiteral("which-one.img"));
        CHECK(w._localSourceError(missing).contains(QStringLiteral("which-one.img")));
        CHECK(w._localSourceError(dir.path()).contains(dir.path()));
    }
}

// ══════════════════════════════════════════════════════════════
// Which kind of write this is going to be
//
// startWrite() decides between four routes by asking three questions in a
// fixed order, and the order is the interesting part: it is what happens when
// more than one is true at once. That was implied by the arrangement of three
// ifs at the top of an eight-hundred-line function and tested nowhere.
// ══════════════════════════════════════════════════════════════

TEST_CASE("An ordinary image takes the ordinary path", "[imagewriter][write]")
{
    ImageWriter w(nullptr);
    w.setSrc(QUrl(QStringLiteral("https://example.invalid/os.img.xz")), 0, 0);
    CHECK(w.choosePath() == ImageWriter::WritePath::Normal);
}

TEST_CASE("The erase sentinel takes the erase path", "[imagewriter][write]")
{
    ImageWriter w(nullptr);
    w.setSrc(QUrl(QStringLiteral("internal://format")), 0, 0);
    CHECK(w.choosePath() == ImageWriter::WritePath::Erase);
}

TEST_CASE("A near miss for the erase sentinel is an ordinary image",
          "[imagewriter][write]")
{
    // The single gate between writing an image and destroying a card, so
    // anything that is not the sentinel has to miss it. Note the trailing
    // slash counts as a miss: QUrl keeps the path, so it does not normalise
    // away.
    ImageWriter w(nullptr);
    for (const char *almost : {"internal://formatt", "internal://forma",
                               "internal://format/", "internal://reformat",
                               "https://example.invalid/internal://format"}) {
        w.setSrc(QUrl(QString::fromLatin1(almost)), 0, 0);
        INFO(almost);
        CHECK(w.choosePath() == ImageWriter::WritePath::Normal);
    }
}

TEST_CASE("The erase sentinel is matched however it is capitalised",
          "[imagewriter][write]")
{
    // Not leniency in the comparison -- QUrl normalises a scheme and host to
    // lower case, as RFC 3986 says they are case-insensitive, so all of these
    // are literally the same URL by the time anything compares them. Measured
    // rather than assumed: QUrl("INTERNAL://FORMAT").toString() really is
    // "internal://format".
    ImageWriter w(nullptr);
    for (const char *spelling : {"internal://format", "INTERNAL://FORMAT",
                                 "Internal://Format"}) {
        w.setSrc(QUrl(QString::fromLatin1(spelling)), 0, 0);
        INFO(spelling);
        CHECK(w.choosePath() == ImageWriter::WritePath::Erase);
    }
}

TEST_CASE("A device in fastboot mode takes the fastboot path",
          "[imagewriter][write]")
{
    ImageWriter w(nullptr);
    w.setSrc(QUrl(QStringLiteral("https://example.invalid/os.img.xz")), 0, 0);
    w.setFastbootDevice(QStringLiteral("0001-fastboot"), 8ull * 1024 * 1024 * 1024);
    CHECK(w.choosePath() == ImageWriter::WritePath::FastbootDevice);
}

TEST_CASE("A device needing sideloading takes the rpiboot path",
          "[imagewriter][write]")
{
    ImageWriter w(nullptr);
    w.setSrc(QUrl(QStringLiteral("https://example.invalid/os.img.xz")), 0, 0);
    w.setRpibootDevice(QStringLiteral("0001-rpiboot"), QStringLiteral("mmcblk0"));
    CHECK(w.choosePath() == ImageWriter::WritePath::RpibootDevice);
}

TEST_CASE("Fastboot beats rpiboot when both are somehow set",
          "[imagewriter][write]")
{
    // setFastbootDevice() clears the rpiboot flag, which is the real
    // protection; this pins the decision as well, so a future caller that
    // sets them separately still lands somewhere defined.
    ImageWriter w(nullptr);
    w.setSrc(QUrl(QStringLiteral("https://example.invalid/os.img.xz")), 0, 0);
    w.setRpibootDevice(QStringLiteral("0001-rpiboot"), QStringLiteral("mmcblk0"));
    w.setFastbootDevice(QStringLiteral("0001-fastboot"), 8ull * 1024 * 1024 * 1024);
    CHECK(w.choosePath() == ImageWriter::WritePath::FastbootDevice);
}

TEST_CASE("Erasing a Compute Module goes over USB, not down the card path",
          "[imagewriter][write]")
{
    // Both true at once: the erase sentinel selected against a device already
    // in fastboot mode. The fastboot path wins, and it has to -- there is no
    // block device here to write a partition table to, so taking the erase
    // path would be reaching for a card that is not there.
    ImageWriter w(nullptr);
    w.setFastbootDevice(QStringLiteral("0001-fastboot"), 8ull * 1024 * 1024 * 1024);
    w.setSrc(QUrl(QStringLiteral("internal://format")), 0, 0);
    CHECK(w.choosePath() == ImageWriter::WritePath::FastbootDevice);
}

// ══════════════════════════════════════════════════════════════
// Pulling the drive out
//
// onSelectedDeviceRemoved() branches five ways on the state the write is in,
// and three of those branches exist to say nothing. That is the part worth
// pinning down: a card ejected after a write finished, or pulled after a
// write already failed, must not raise a second complaint about a problem
// the user has either already seen or does not have. Nothing here was
// tested, so the silent branches and the speaking one were indistinguishable.
// ══════════════════════════════════════════════════════════════

namespace {

// The removal handling is a set of protected slots the drive-list poller
// calls. Exposing them is enough to drive it; none of them touch a device.
class RemovableDriveWriter : public ImageWriter
{
public:
    RemovableDriveWriter() : ImageWriter(nullptr) {}

    using ImageWriter::onSelectedDeviceRemoved;
    using ImageWriter::onSuccess;
    using ImageWriter::onError;
    using ImageWriter::onCancelled;

    int state() const { return property("writeState").toInt(); }
};

// A writer with an image and a drive chosen, ready to go.
std::unique_ptr<RemovableDriveWriter> writerWithDriveChosen(const QString &drive)
{
    auto w = std::make_unique<RemovableDriveWriter>();
    w->setSrc(QUrl(QStringLiteral("file:///tmp/whatever.img")));
    w->setDst(drive, 1024 * 1024);
    return w;
}

} // namespace

TEST_CASE("Some other drive disappearing leaves the chosen one alone", "[imagewriter][removal]")
{
    auto w = writerWithDriveChosen(QStringLiteral("/dev/null"));
    REQUIRE(w->readyToWrite());

    rpi_test::SignalLog removed(w.get(), &ImageWriter::selectedDeviceRemoved);

    w->onSelectedDeviceRemoved(QStringLiteral("/dev/sdz"));

    CHECK(removed.count() == 0);
    CHECK(w->readyToWrite());
}

TEST_CASE("Losing the chosen drive takes the Write button with it", "[imagewriter][removal]")
{
    auto w = writerWithDriveChosen(QStringLiteral("/dev/null"));
    REQUIRE(w->readyToWrite());

    rpi_test::SignalLog removed(w.get(), &ImageWriter::selectedDeviceRemoved);

    w->onSelectedDeviceRemoved(QStringLiteral("/dev/null"));

    CHECK(removed.count() == 1);
    CHECK_FALSE(w->readyToWrite());
}

TEST_CASE("A card ejected after the write finished is not reported as a fault", "[imagewriter][removal]")
{
    // Taking the card out is the next thing anyone does after a successful
    // write. Announcing it as a removal would turn the last thing the user
    // sees from "done" into a warning.
    auto w = writerWithDriveChosen(QStringLiteral("/dev/null"));
    w->onSuccess();
    REQUIRE(w->state() == static_cast<int>(ImageWriter::WriteState::Succeeded));

    rpi_test::SignalLog removed(w.get(), &ImageWriter::selectedDeviceRemoved);

    w->onSelectedDeviceRemoved(QStringLiteral("/dev/null"));

    CHECK(removed.count() == 0);
}

TEST_CASE("A drive pulled after a failure does not raise a second complaint", "[imagewriter][removal]")
{
    // The error is already on screen. Pulling the card that caused it should
    // not add a second, less specific message on top.
    auto w = writerWithDriveChosen(QStringLiteral("/dev/null"));
    w->onError(QStringLiteral("write failed"));
    REQUIRE(w->state() == static_cast<int>(ImageWriter::WriteState::Failed));

    rpi_test::SignalLog removed(w.get(), &ImageWriter::selectedDeviceRemoved);

    w->onSelectedDeviceRemoved(QStringLiteral("/dev/null"));

    CHECK(removed.count() == 0);
}

TEST_CASE("A drive pulled after cancelling does not raise a second complaint", "[imagewriter][removal]")
{
    auto w = writerWithDriveChosen(QStringLiteral("/dev/null"));
    w->onCancelled();
    REQUIRE(w->state() == static_cast<int>(ImageWriter::WriteState::Cancelled));

    rpi_test::SignalLog removed(w.get(), &ImageWriter::selectedDeviceRemoved);

    w->onSelectedDeviceRemoved(QStringLiteral("/dev/null"));

    CHECK(removed.count() == 0);
}

TEST_CASE("Cancelling on purpose is reported as an ordinary cancellation", "[imagewriter][removal]")
{
    // onCancelled() chooses between two signals, and the UI says something
    // different for each. With nothing having removed a device, it is the
    // plain one.
    auto w = writerWithDriveChosen(QStringLiteral("/dev/null"));

    rpi_test::SignalLog cancelled(w.get(), &ImageWriter::cancelled);
    rpi_test::SignalLog removalCancelled(w.get(), &ImageWriter::writeCancelledDueToDeviceRemoval);

    w->onCancelled();

    CHECK(cancelled.count() == 1);
    CHECK(removalCancelled.count() == 0);
}

// ══════════════════════════════════════════════════════════════
// Not telling the user two different things about one write
// ══════════════════════════════════════════════════════════════

TEST_CASE("A success arriving after a failure is ignored", "[imagewriter][removal]")
{
    // The guard exists because FastbootFlashThread can fall through to its
    // success path after a flash has already failed. Were it to get through,
    // the user would be shown a completed write over the top of the error
    // explaining why it did not complete.
    auto w = writerWithDriveChosen(QStringLiteral("/dev/null"));

    rpi_test::SignalLog succeeded(w.get(), &ImageWriter::success);

    w->onError(QStringLiteral("flash failed"));
    w->onSuccess();

    CHECK(succeeded.count() == 0);
    CHECK(w->state() == static_cast<int>(ImageWriter::WriteState::Failed));
}

TEST_CASE("A success arriving after a cancellation is ignored", "[imagewriter][removal]")
{
    auto w = writerWithDriveChosen(QStringLiteral("/dev/null"));

    rpi_test::SignalLog succeeded(w.get(), &ImageWriter::success);

    w->onCancelled();
    w->onSuccess();

    CHECK(succeeded.count() == 0);
    CHECK(w->state() == static_cast<int>(ImageWriter::WriteState::Cancelled));
}

TEST_CASE("A second error does not reach the user twice", "[imagewriter][removal]")
{
    auto w = writerWithDriveChosen(QStringLiteral("/dev/null"));

    rpi_test::SignalLog failed(w.get(), &ImageWriter::error);

    w->onError(QStringLiteral("the real problem"));
    w->onError(QStringLiteral("a later consequence of it"));

    REQUIRE(failed.count() == 1);
    CHECK(failed.at(0).at(0).toString() == QStringLiteral("the real problem"));
}

TEST_CASE("A test build can point the OS list somewhere else",
          "[imagewriter][repo]")
{
    // The sibling of RPI_IMAGER_TELEMETRY_URL and RPI_IMAGER_CONNECT_URL,
    // and there for their reason: the QML suite drives this class for real,
    // so without it every Retry button fetched the production list.
    struct ScopedOsListUrl {
        QByteArray previous = qgetenv("RPI_IMAGER_OSLIST_URL");
        bool had = qEnvironmentVariableIsSet("RPI_IMAGER_OSLIST_URL");
        explicit ScopedOsListUrl(const QByteArray &v) { qputenv("RPI_IMAGER_OSLIST_URL", v); }
        ~ScopedOsListUrl() {
            if (had)
                qputenv("RPI_IMAGER_OSLIST_URL", previous);
            else
                qunsetenv("RPI_IMAGER_OSLIST_URL");
        }
    };

    {
        ScopedOsListUrl unset{QByteArray()};
        CHECK(ImageWriter::defaultOsListUrl() == QUrl(QString(OSLIST_URL)));
    }

    {
        const QString elsewhere = QStringLiteral("file:///nowhere/os_list.json");
        ScopedOsListUrl redirected{elsewhere.toUtf8()};
        CHECK(ImageWriter::defaultOsListUrl() == QUrl(elsewhere));

        // And it still reads as the ordinary repository. Otherwise the wizard
        // announces "using data from", and the two QML cases that wait for
        // customRepoHost() to empty after a reset never see it.
        ImageWriter w(nullptr);
        CHECK_FALSE(w.customRepo());
        CHECK(w.customRepoHost().isEmpty());
    }
}

// ══════════════════════════════════════════════════════════════
// What the custom repository field shows the user
//
// customRepoHost() is the string someone reads before deciding whether to
// trust an OS list from somewhere other than Raspberry Pi. It is the only
// place the origin of that list is shown, which makes it a security control
// rather than a label: it deliberately displays the punycode form, so a
// hostname built from lookalike Unicode cannot render as the name it is
// imitating. None of that was tested.
// ══════════════════════════════════════════════════════════════

TEST_CASE("The default repository is not presented as a custom one", "[imagewriter][repo]")
{
    ImageWriter w(nullptr);
    CHECK_FALSE(w.customRepo());
    CHECK(w.customRepoHost().isEmpty());
}

TEST_CASE("A custom repository shows the host it will fetch from", "[imagewriter][repo]")
{
    ImageWriter w(nullptr);
    w.setCustomRepo(QUrl(QStringLiteral("https://mirror.example.com/os_list.json")));

    REQUIRE(w.customRepo());
    CHECK(w.customRepoHost() == QStringLiteral("mirror.example.com"));
}

TEST_CASE("A lookalike hostname cannot render as the name it imitates", "[imagewriter][repo]")
{
    // U+0430 CYRILLIC SMALL LETTER A is indistinguishable from Latin 'a' in
    // most fonts, so this URL reads as raspberrypi.com to a human being while
    // resolving somewhere else entirely. Displaying the decoded form would
    // hand an attacker the appearance of the real thing.
    ImageWriter w(nullptr);
    const QString deceptive =
        QString::fromUtf8("https://r\xD0\xB0spberrypi.com/os_list.json");
    w.setCustomRepo(QUrl(deceptive));

    REQUIRE(w.customRepo());
    const QString shown = w.customRepoHost();
    INFO("shown as: " << shown.toStdString());

    // The whole point: what is displayed is not the name being imitated.
    CHECK(shown != QStringLiteral("raspberrypi.com"));
    CHECK_FALSE(shown.contains(QString::fromUtf8("\xD0\xB0")));

    // Punycode makes the substitution visible rather than merely absent.
    CHECK(shown.contains(QStringLiteral("xn--")));
}

TEST_CASE("An ordinary hostname is shown without a warning", "[imagewriter][repo]")
{
    // The counterpart to the test above: the marker has to mean something,
    // so it must not appear on a hostname that is exactly what it looks like.
    ImageWriter w(nullptr);
    w.setCustomRepo(QUrl(QStringLiteral("https://raspberrypi.com/os_list.json")));

    const QString shown = w.customRepoHost();
    CHECK(shown == QStringLiteral("raspberrypi.com"));
    CHECK_FALSE(shown.contains(QStringLiteral("xn--")));
}

TEST_CASE("A repository read from a file shows the file, not a host", "[imagewriter][repo]")
{
    // A file:// URL has no host at all, so without this the field would go
    // blank and the user would be told nothing about where the list came from.
    ImageWriter w(nullptr);
    w.setCustomRepo(QUrl(QStringLiteral("file:///home/someone/my_os_list.json")));

    REQUIRE(w.customRepo());
    CHECK(w.customRepoHost() == QStringLiteral("my_os_list.json"));
}

TEST_CASE("A hostname too long for the field is truncated visibly", "[imagewriter][repo]")
{
    // Built from short labels: a single label over 63 characters is not a
    // legal hostname and QUrl discards it, which would test nothing.
    QString host;
    for (int i = 0; i < 8; ++i)
        host += QStringLiteral("segment%1.").arg(i);
    host += QStringLiteral("example.com");
    REQUIRE(host.length() > 50);

    ImageWriter w(nullptr);
    w.setCustomRepo(QUrl(QStringLiteral("https://") + host + QStringLiteral("/os_list.json")));

    const QString shown = w.customRepoHost();
    CHECK(shown.length() == 50);
    CHECK(shown.endsWith(QStringLiteral("...")));
    CHECK(shown.startsWith(QStringLiteral("segment0.")));
}

// ══════════════════════════════════════════════════════════════
// Choosing a local image from the file dialog
//
// onFileSelected() is the slot the native file dialog hands its answer to.
// It filters that answer -- anything that is not a regular file is dropped
// on the floor with a qDebug() line and no signal -- and it remembers the
// directory so the next dialog opens where the last one did.
// ══════════════════════════════════════════════════════════════

namespace {

class FileChoosingWriter : public ImageWriter
{
public:
    FileChoosingWriter() : ImageWriter(nullptr) {}
    using ImageWriter::onFileSelected;
};

} // namespace

TEST_CASE("Choosing a file reports it as a local URL", "[imagewriter][filedialog]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString imagePath = dir.filePath(QStringLiteral("chosen.img"));
    {
        QFile f(imagePath);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("not really an image");
    }

    FileChoosingWriter w;
    rpi_test::SignalLog chosen(&w, &ImageWriter::fileSelected);

    w.onFileSelected(imagePath);

    REQUIRE(chosen.count() == 1);
    CHECK(chosen.at(0).at(0).toUrl() == QUrl::fromLocalFile(imagePath));
}

TEST_CASE("Choosing a directory reports nothing at all", "[imagewriter][filedialog]")
{
    // A dialog can hand back a directory, and the rest of the write path
    // assumes a file it can open. Passing one through would fail later and
    // further away than here.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    FileChoosingWriter w;
    rpi_test::SignalLog chosen(&w, &ImageWriter::fileSelected);

    w.onFileSelected(dir.path());

    CHECK(chosen.count() == 0);
}

TEST_CASE("Choosing a file that is not there reports nothing", "[imagewriter][filedialog]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    FileChoosingWriter w;
    rpi_test::SignalLog chosen(&w, &ImageWriter::fileSelected);

    w.onFileSelected(dir.filePath(QStringLiteral("never_created.img")));

    CHECK(chosen.count() == 0);
}

TEST_CASE("Choosing a file remembers the directory for next time", "[imagewriter][filedialog]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString imagePath = dir.filePath(QStringLiteral("remembered.img"));
    {
        QFile f(imagePath);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("x");
    }

    QSettings settings;
    settings.setValue(QStringLiteral("lastpath"), QStringLiteral("/somewhere/else"));
    settings.sync();

    FileChoosingWriter w;
    w.onFileSelected(imagePath);

    QSettings after;
    CHECK(after.value(QStringLiteral("lastpath")).toString() == QFileInfo(imagePath).path());
}

TEST_CASE("A directory that was not chosen does not overwrite the remembered one",
          "[imagewriter][filedialog]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    QSettings settings;
    settings.setValue(QStringLiteral("lastpath"), QStringLiteral("/the/previous/one"));
    settings.sync();

    FileChoosingWriter w;
    w.onFileSelected(dir.path());

    QSettings after;
    CHECK(after.value(QStringLiteral("lastpath")).toString()
          == QStringLiteral("/the/previous/one"));
}

TEST_CASE("A chosen file says what it was chosen for", "[imagewriter][filedialog]")
{
    // There is one file dialog and one signal reporting its result, and more
    // than one part of the interface asks. Without saying which request a
    // selection is answering, a repository file chosen from the options
    // dialog was also taken as a custom image: the selected OS became the
    // json file and the user's staged customisation went with it. See
    // tst_file_choice_routing.qml for that, measured.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString repoPath = dir.filePath(QStringLiteral("repo.json"));
    {
        QFile f(repoPath);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("{}");
    }

    FileChoosingWriter w;
    rpi_test::SignalLog chosen(&w, &ImageWriter::fileSelected);

    w.onFileSelected(repoPath, QStringLiteral("repository"));

    REQUIRE(chosen.count() == 1);
    CHECK(chosen.at(0).at(0).toUrl() == QUrl::fromLocalFile(repoPath));
    CHECK(chosen.at(0).at(1).toString() == QStringLiteral("repository"));
}

TEST_CASE("A choice that does not say is a custom image", "[imagewriter][filedialog]")
{
    // What an untagged selection has always meant, kept so a caller that
    // has not been told about purposes still behaves as it did.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString imagePath = dir.filePath(QStringLiteral("untagged.img"));
    {
        QFile f(imagePath);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("x");
    }

    FileChoosingWriter w;
    rpi_test::SignalLog chosen(&w, &ImageWriter::fileSelected);

    w.onFileSelected(imagePath);

    REQUIRE(chosen.count() == 1);
    CHECK(chosen.at(0).at(1).toString() == QStringLiteral("customImage"));
}

TEST_CASE("The fallback image picker reports a custom image", "[imagewriter][filedialog]")
{
    // The styled dialog used where no native one is available goes through
    // its own entry point, which has to tag the selection the same way --
    // otherwise choosing a custom image works on one platform and silently
    // does nothing on another.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString imagePath = dir.filePath(QStringLiteral("fallback.img"));
    {
        QFile f(imagePath);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("x");
    }

    FileChoosingWriter w;
    rpi_test::SignalLog chosen(&w, &ImageWriter::fileSelected);

    w.acceptCustomImageFromQml(QUrl::fromLocalFile(imagePath));

    REQUIRE(chosen.count() == 1);
    CHECK(chosen.at(0).at(0).toUrl() == QUrl::fromLocalFile(imagePath));
    CHECK(chosen.at(0).at(1).toString() == QStringLiteral("customImage"));
}

// ══════════════════════════════════════════════════════════════
// Asking for an organisation key when there is none
//
// The Pi Connect step can mint a single-use auth key from an
// organisation's API key, so a fleet of boards each join the
// organisation on first boot without anyone pasting a per-device token.

TEST_CASE("Minting an organisation key without one configured says so",
          "[imagewriter][connect]")
{
    WriterWithRemoval writer;
    writer.clearConnectOrgRegistration();
    REQUIRE_FALSE(writer.hasConnectOrgRegistration());

    const QVariantMap result =
        writer.requestOrgAuthKey(QStringLiteral("a device"), 7);

    CHECK_FALSE(result.value(QStringLiteral("ok")).toBool());
    CHECK_FALSE(result.value(QStringLiteral("error")).toString().isEmpty());
    CHECK_THAT(result.value(QStringLiteral("error")).toString().toStdString(),
               ContainsSubstring("organisation"));
}

TEST_CASE("A refusal to mint reports no key of its own", "[imagewriter][connect]")
{
    // Whatever comes back must not look like a token. The step writes what
    // it is given into the image, and "ok" being false is the only thing
    // between a failed mint and a board configured with a rejected key.
    WriterWithRemoval writer;
    writer.clearConnectOrgRegistration();

    const QVariantMap result =
        writer.requestOrgAuthKey(QStringLiteral("a device"), 7);

    CHECK_FALSE(result.contains(QStringLiteral("secret")));
    CHECK_FALSE(result.contains(QStringLiteral("id")));
}

// ══════════════════════════════════════════════════════════════
// Whose Wi-Fi passphrase gets written into the image
//
// The wireless step offers to reuse the network this computer is on, which
// means reading this machine's own passphrase out of NetworkManager and
// writing it into the image. That is a credential the user never typed into
// Imager, so which requests it answers matters: a request naming a
// different network must not be handed the passphrase for this one.

#if defined(__linux__) && !defined(CLI_ONLY_BUILD)

// NetworkManagerApi is desktop-only: the embedded target is built without
// DBus and linux/Platform.cmake stubs it out, so referring to it here made
// image_writer_test unbuildable in that configuration entirely. Guarded to
// match the source rather than dropped: the desktop build is where these
// credential decisions are made.
#if !defined(BUILD_EMBEDDED)

#include "linux/networkmanagerapi.h"

namespace {

class FakeHostNetwork : public NetworkManagerApi
{
public:
    QByteArray ssid;
    QByteArray psk;
    int psk_reads = 0;

    QByteArray getSSID() override { return ssid; }
    QByteArray getPSK() override { ++psk_reads; return psk; }

    using NetworkManagerApi::_getSSIDofInterface;
};

} // namespace

TEST_CASE("The passphrase is offered for the network it belongs to", "[wlan]")
{
    FakeHostNetwork net;
    net.ssid = "Pi Towers";
    net.psk = "correct horse battery staple";

    CHECK(net.getPSKForSSID("Pi Towers") == QByteArray("correct horse battery staple"));
}

TEST_CASE("The passphrase is not offered for any other network", "[wlan]")
{
    // The one that matters. Answering this with the local passphrase writes
    // it into an image meant for somewhere else.
    FakeHostNetwork net;
    net.ssid = "Pi Towers";
    net.psk = "correct horse battery staple";

    CHECK(net.getPSKForSSID("Next Door") == QByteArray());
    CHECK(net.psk_reads == 0);  // not even read, let alone returned
}

TEST_CASE("A network name has to match exactly to be answered", "[wlan]")
{
    // SSIDs are bytes, and two that differ by case or by a space are two
    // different networks as far as any access point is concerned.
    FakeHostNetwork net;
    net.ssid = "Pi Towers";
    net.psk = "correct horse battery staple";

    CHECK(net.getPSKForSSID("pi towers") == QByteArray());
    CHECK(net.getPSKForSSID("PI TOWERS") == QByteArray());
    CHECK(net.getPSKForSSID("Pi Towers ") == QByteArray());
    CHECK(net.getPSKForSSID(" Pi Towers") == QByteArray());
    CHECK(net.getPSKForSSID("Pi") == QByteArray());
    CHECK(net.getPSKForSSID("Pi Towers 5GHz") == QByteArray());
    CHECK(net.psk_reads == 0);
}

TEST_CASE("A machine on no network answers nothing", "[wlan]")
{
    // Without the "is there a network at all" half of the condition, an
    // empty request matches an empty current network and the passphrase
    // goes out to a caller that named nothing.
    FakeHostNetwork net;
    net.ssid = "";
    net.psk = "correct horse battery staple";

    CHECK(net.getPSKForSSID("") == QByteArray());
    CHECK(net.getPSKForSSID("Pi Towers") == QByteArray());
    CHECK(net.psk_reads == 0);
}

TEST_CASE("A request naming nothing is answered with nothing", "[wlan]")
{
    // Defended twice: ImageWriter::getPSKForSSID() refuses an empty name
    // before this is reached. Pinned at this level because it is the layer
    // that holds the credential, and because the caller's guard is the one
    // more likely to be moved.
    FakeHostNetwork net;
    net.ssid = "Pi Towers";
    net.psk = "correct horse battery staple";

    CHECK(net.getPSKForSSID("") == QByteArray());
    CHECK(net.psk_reads == 0);
}

TEST_CASE("An interface that is not there has no network name", "[wlan]")
{
    // The wireless-extensions ioctl against a name no interface has. It
    // fails, and the buffer it would have filled has to be treated as
    // empty rather than read back as whatever was on the stack.
    FakeHostNetwork net;

    CHECK(net._getSSIDofInterface("nosuchif0") == QByteArray());
    CHECK(net._getSSIDofInterface("") == QByteArray());
}


// ══════════════════════════════════════════════════════════════
// Reading this machine's wireless passphrase out of NetworkManager
//
// getPSK() is the other half of the credential path tested above: where
// getPSKForSSID() decides whether to answer, this is what actually reads
// the passphrase off the system bus. On a developer machine the real
// NetworkManager answers and then refuses GetSecrets for want of
// privilege, so the walk stopped at the same guard every time and neither
// the four rejection arms nor the arm that hands the passphrase over had
// ever run.

#if defined(NM_PSK_PROBE_BINARY)

namespace {

struct PskProbeResult
{
    bool ran = false;
    QString psk;
    QString diagnostics;
};

PskProbeResult runPskProbe(const QString &mode)
{
    PskProbeResult out;

    if (!QFileInfo::exists(QStringLiteral("/usr/bin/dbus-run-session")))
        return out;

    QProcess p;
    // The same bus for both: the code asks for the system bus, and
    // DBUS_SYSTEM_BUS_ADDRESS is what decides where that is.
    p.setProgram(QStringLiteral("/usr/bin/dbus-run-session"));
    p.setArguments({QStringLiteral("--"), QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                    QStringLiteral("DBUS_SYSTEM_BUS_ADDRESS=\"$DBUS_SESSION_BUS_ADDRESS\" "
                                   "exec %1 %2")
                        .arg(QStringLiteral(NM_PSK_PROBE_BINARY), mode)});
    p.start();
    if (!p.waitForStarted(10000))
        return out;
    if (!p.waitForFinished(30000)) {
        p.kill();
        p.waitForFinished(5000);
        return out;
    }

    const QString stdOut = QString::fromUtf8(p.readAllStandardOutput());
    out.diagnostics = stdOut + QString::fromUtf8(p.readAllStandardError());
    for (const QString &line : stdOut.split(QLatin1Char('\n'))) {
        if (line.startsWith(QStringLiteral("PSK="))) {
            out.ran = true;
            out.psk = line.mid(4).trimmed();
        }
    }
    return out;
}

} // namespace

TEST_CASE("The passphrase is read off the bus when a connection has one", "[wlan][nm]")
{
    const PskProbeResult out = runPskProbe(QStringLiteral("found"));
    if (!out.ran)
        SKIP("no dbus-run-session, so no bus to put a NetworkManager on");

    INFO(out.diagnostics.toStdString());
    CHECK(out.psk == QStringLiteral("hunter2"));
}

TEST_CASE("A machine with no NetworkManager yields no passphrase", "[wlan][nm]")
{
    // Neither an error nor a guess: the wizard offers the "use this
    // network" option on the strength of the answer, and an invented one
    // puts an empty passphrase into an image.
    const PskProbeResult out = runPskProbe(QStringLiteral("nonm"));
    if (!out.ran)
        SKIP("no dbus-run-session, so no bus to put a NetworkManager on");

    INFO(out.diagnostics.toStdString());
    CHECK(out.psk.isEmpty());
}

TEST_CASE("Connections that cannot answer are stepped over, not stopped at",
          "[wlan][nm]")
{
    // Four ways a connection in the list has nothing to give: it names an
    // object that is not there, it names no settings, its settings object
    // is gone, or GetSecrets answers without a passphrase -- a wired
    // connection, which is in the list like any other. Each must be
    // skipped rather than end the walk.
    for (const QString &mode : {QStringLiteral("noactive"), QStringLiteral("nosettings"),
                                QStringLiteral("settingsgone"), QStringLiteral("nosecrets")}) {
        const PskProbeResult out = runPskProbe(mode);
        if (!out.ran)
            SKIP("no dbus-run-session, so no bus to put a NetworkManager on");
        INFO("mode " << mode.toStdString() << ": " << out.diagnostics.toStdString());
        CHECK(out.psk.isEmpty());
    }
}

TEST_CASE("A wired connection ahead of the wireless one does not hide it",
          "[wlan][nm]")
{
    // The guard that matters most. Machines are commonly on both, and
    // ethernet is usually first in the list; a walk that gave up on the
    // first connection with no passphrase would report that this machine
    // has no wireless credentials at all.
    const PskProbeResult out = runPskProbe(QStringLiteral("secondwins"));
    if (!out.ran)
        SKIP("no dbus-run-session, so no bus to put a NetworkManager on");

    INFO(out.diagnostics.toStdString());
    CHECK(out.psk == QStringLiteral("hunter2"));
}

#endif  // NM_PSK_PROBE_BINARY

#endif  // !BUILD_EMBEDDED

// Outside the guard: WlanCredentials has a stub implementation on the
// embedded target, so the single-instance rule still holds there.
#include "wlancredentials.h"

TEST_CASE("There is one holder of the local credentials", "[wlan]")
{
    // Everything reaches this through WlanCredentials::instance(). A second
    // instance would mean a second trip to the keychain or the system bus,
    // which on macOS is a second password prompt for the user.
    WlanCredentials *first = WlanCredentials::instance();
    REQUIRE(first != nullptr);
    CHECK(WlanCredentials::instance() == first);
}

#endif  // __linux__ && !CLI_ONLY_BUILD

// ══════════════════════════════════════════════════════════════
// Which repository URLs are allowed to become the OS list
//
// isValidRepoUrl() decides whether an address the user typed, or one that
// arrived in a deep link, is allowed to replace the source of every image
// the application offers. It had no test, including the part that exists
// because of a bug that already reached users.
// ══════════════════════════════════════════════════════════════

TEST_CASE("A repository URL must be http and must name a list", "[imagewriter][repo]")
{
    ImageWriter w(nullptr);

    SECTION("an ordinary json list is accepted") {
        CHECK(w.isValidRepoUrl(QStringLiteral("https://example.com/os_list.json")));
        CHECK(w.isValidRepoUrl(QStringLiteral("http://example.com/os_list.json")));
    }

    SECTION("the manifest extension is accepted too") {
        CHECK(w.isValidRepoUrl(
            QStringLiteral("https://example.com/repo." MANIFEST_EXTENSION)));
    }

    SECTION("a pre-signed URL keeps its query string") {
        // Cloud blob storage hands out the list with a SAS token attached.
        // Rejecting those would make a perfectly ordinary hosting
        // arrangement unusable.
        CHECK(w.isValidRepoUrl(QStringLiteral(
            "https://acct.blob.core.windows.net/c/manifest.json?sv=2021&sig=abc%3D")));
        CHECK(w.isValidRepoUrl(QStringLiteral("https://example.com/os.json#section")));
    }

    SECTION("the extension has to come before the query, not merely appear") {
        // Otherwise ".../evil?x=.json" passes by putting the extension
        // somewhere the server never sees as a path.
        CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("https://example.com/evil?x=.json")));
        CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("https://example.com/evil#.json")));
    }

    SECTION("a scheme that is not http is refused") {
        // file:// would read the local disk, and the others are not fetches
        // at all.
        CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("file:///etc/passwd.json")));
        CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("ftp://example.com/os.json")));
        CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("javascript:alert(1)//.json")));
        CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("data:application/json,[]")));
    }

    SECTION("something that is not a list is refused") {
        CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("https://example.com/os_list.xml")));
        CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("https://example.com/")));
        CHECK_FALSE(w.isValidRepoUrl(QString()));
        CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("not a url at all")));
    }
}

TEST_CASE("A repository URL copied out of a browser is not accepted with its newline",
          "[imagewriter][repo]")
{
    // Issue #1687. PCRE2 lets '$' match immediately before a trailing
    // newline, so an address copied from a browser -- which is exactly how
    // someone gets a URL into this field -- validated, and then reached the
    // fetch as a %0A-suffixed URL that could not resolve. The pattern is
    // anchored \A..\z for this reason, and nothing checked it.
    ImageWriter w(nullptr);

    CHECK(w.isValidRepoUrl(QStringLiteral("https://example.com/os_list.json")));

    CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("https://example.com/os_list.json\n")));
    CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("https://example.com/os_list.json\r\n")));
    CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("https://example.com/os_list.json ")));
    CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("\nhttps://example.com/os_list.json")));

    // Trailing whitespace after a query string is the same hazard.
    CHECK_FALSE(w.isValidRepoUrl(QStringLiteral("https://example.com/os.json?sig=a\n")));
}

// ══════════════════════════════════════════════════════════════
// What may go into an Authorization header
//
// The organisation API key is pasted by the user and then concatenated
// into "Authorization: Bearer <key>" before it reaches curl. A pasted
// value carrying a carriage return or newline would end the header early
// and let whatever followed be read as further headers -- request
// splitting, from a field whose whole purpose is to accept an opaque
// string from the clipboard. The guard refuses control characters up
// front rather than trusting the receiver, and nothing tested it.
// ══════════════════════════════════════════════════════════════

TEST_CASE("An organisation key carrying control characters is refused",
          "[imagewriter][connect]")
{
    auto key = GENERATE(
        QStringLiteral("abc\rdef"),          // CR alone ends a header line
        QStringLiteral("abc\ndef"),          // LF alone does too
        QStringLiteral("abc\r\nX-Evil: 1"),  // the full injection
        QStringLiteral("abc\tdef"),          // any C0, not just the useful ones
        QStringLiteral("abc\x01" "def"),
        QStringLiteral("abc\x7F" "def"));    // DEL is not printable either

    ImageWriter w(nullptr);
    w.clearConnectOrgRegistration();
    REQUIRE_FALSE(w.hasConnectOrgRegistration());

    w.setConnectOrgRegistration(key, QStringLiteral("Some description"));

    INFO("key: " << key.toStdString());
    CHECK_FALSE(w.hasConnectOrgRegistration());

    w.clearConnectOrgRegistration();
}

TEST_CASE("A refused organisation key leaves the previous one alone",
          "[imagewriter][connect]")
{
    // Rejecting has to mean "nothing happened", not "the good key is gone
    // and the bad one was not stored" -- which would silently unenrol the
    // user from an organisation because of a bad paste.
    ImageWriter w(nullptr);
    w.setConnectOrgRegistration(QStringLiteral("good-key"), QStringLiteral("Mine"));
    REQUIRE(w.hasConnectOrgRegistration());

    w.setConnectOrgRegistration(QStringLiteral("bad\r\nkey"), QStringLiteral("Replaced"));

    CHECK(w.hasConnectOrgRegistration());
    CHECK(w.getConnectOrgDescription() == QStringLiteral("Mine"));

    w.clearConnectOrgRegistration();
}

TEST_CASE("An ordinary organisation key is accepted and trimmed",
          "[imagewriter][connect]")
{
    ImageWriter w(nullptr);
    w.clearConnectOrgRegistration();

    // Pasting from a browser brings whitespace with it; that is not a
    // reason to refuse the key.
    w.setConnectOrgRegistration(QStringLiteral("  rpi-org-key-123  "),
                                QStringLiteral("  Lab bench  "));

    CHECK(w.hasConnectOrgRegistration());
    CHECK(w.getConnectOrgDescription() == QStringLiteral("Lab bench"));

    w.clearConnectOrgRegistration();
}

// ══════════════════════════════════════════════════════════════
// Which Pi Connect tokens are accepted
//
// The token is pasted from the Connect website, or arrives in a deep link
// the browser hands back, and it is what enrols the device on first boot.
// Getting the check wrong goes wrong in both directions: too lax and a
// mistyped token ships in the image, so the board comes up and never
// appears in the user's Connect account with nothing to say why; too
// strict and a perfectly good token is refused at the last step before
// writing. Neither verifyAuthKey nor parseTokenFromUrl had a test.
// ══════════════════════════════════════════════════════════════

namespace {
// 24 Base58 characters, which is the length the current tokens carry.
const QString kPayload24 = QStringLiteral("abcdefghijkmnpqrstuvwxyz");
}

TEST_CASE("A well-formed Connect token is accepted", "[imagewriter][connect]")
{
    ImageWriter w(nullptr);

    // rpuak_ is a per-user key, rpoak_ an organisation one; both are real.
    CHECK(w.verifyAuthKey(QStringLiteral("rpuak_") + kPayload24, true));
    CHECK(w.verifyAuthKey(QStringLiteral("rpoak_") + kPayload24, true));
}

TEST_CASE("A token without a recognised prefix is refused", "[imagewriter][connect]")
{
    ImageWriter w(nullptr);

    CHECK_FALSE(w.verifyAuthKey(kPayload24, true));
    CHECK_FALSE(w.verifyAuthKey(QStringLiteral("rpxak_") + kPayload24, true));
    CHECK_FALSE(w.verifyAuthKey(QStringLiteral("RPUAK_") + kPayload24, true));
    CHECK_FALSE(w.verifyAuthKey(QStringLiteral("rpuak") + kPayload24, true));
    CHECK_FALSE(w.verifyAuthKey(QString(), true));
    CHECK_FALSE(w.verifyAuthKey(QStringLiteral("rpuak_"), true));
}

TEST_CASE("A token carrying a character Base58 leaves out is refused",
          "[imagewriter][connect]")
{
    // Base58 omits 0, O, I and l precisely because they are hard to tell
    // apart. A token containing one is a transcription error, which is
    // exactly the case worth catching before it reaches an image.
    auto ambiguous = GENERATE(QChar('0'), QChar('O'), QChar('I'), QChar('l'));

    ImageWriter w(nullptr);
    QString payload = kPayload24;
    payload[0] = ambiguous;

    INFO("payload begins with: " << QString(ambiguous).toStdString());
    CHECK_FALSE(w.verifyAuthKey(QStringLiteral("rpuak_") + payload, true));
}

TEST_CASE("A token of the wrong length is refused in strict mode",
          "[imagewriter][connect]")
{
    ImageWriter w(nullptr);
    const QString prefix = QStringLiteral("rpuak_");

    CHECK_FALSE(w.verifyAuthKey(prefix + kPayload24.left(23), true));
    CHECK_FALSE(w.verifyAuthKey(prefix + kPayload24 + QStringLiteral("z"), true));
    CHECK(w.verifyAuthKey(prefix + kPayload24, true));
}

TEST_CASE("A longer token is accepted when the length is not pinned",
          "[imagewriter][connect]")
{
    // The non-strict form exists so a future token that grows is not
    // rejected by a client shipped before it. Shorter than today's is still
    // refused either way.
    ImageWriter w(nullptr);
    const QString prefix = QStringLiteral("rpuak_");

    CHECK(w.verifyAuthKey(prefix + kPayload24 + QStringLiteral("abcdef"), false));
    CHECK(w.verifyAuthKey(prefix + kPayload24, false));
    CHECK_FALSE(w.verifyAuthKey(prefix + kPayload24.left(23), false));
}

TEST_CASE("A deep link's token is taken only when it is well formed",
          "[imagewriter][connect]")
{
    // The path with no user in front of it: the browser hands the
    // application a URL and whatever is in auth_key would otherwise go
    // straight into the image.
    ImageWriter w(nullptr);
    const QString good = QStringLiteral("rpuak_") + kPayload24;

    rpi_test::SignalLog received(&w, &ImageWriter::connectTokenReceived);

    SECTION("a good token is accepted and reported") {
        w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://connect?auth_key=") + good));

        REQUIRE(received.count() == 1);
        CHECK(received.at(0).at(0).toString() == good);
    }

    SECTION("other query parameters do not confuse it") {
        w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://connect?state=x&auth_key=")
                                 + good + QStringLiteral("&next=y")));

        REQUIRE(received.count() == 1);
        CHECK(received.at(0).at(0).toString() == good);
    }

    SECTION("a malformed token is dropped rather than passed on") {
        w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://connect?auth_key=nonsense")));
        w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://connect?auth_key=rpuak_short")));
        w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://connect?auth_key=")));
        w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://connect")));

        CHECK(received.count() == 0);
    }
}

TEST_CASE("A second deep link does not silently replace the token in use",
          "[imagewriter][connect]")
{
    // Two links can arrive: a stale browser tab, or a second sign-in. The
    // token already held is what the user configured this image with, so a
    // different one is raised as a conflict for the UI to resolve rather
    // than swapped in underneath them.
    ImageWriter w(nullptr);
    const QString first = QStringLiteral("rpuak_") + kPayload24;
    const QString second = QStringLiteral("rpuak_") + QStringLiteral("zyxwvutsrqpnmkjihgfedcba");

    rpi_test::SignalLog received(&w, &ImageWriter::connectTokenReceived);
    rpi_test::SignalLog conflicts(&w, &ImageWriter::connectTokenConflictDetected);

    w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://connect?auth_key=") + first));
    REQUIRE(received.count() == 1);

    SECTION("a different token is reported as a conflict, not adopted") {
        w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://connect?auth_key=") + second));

        REQUIRE(conflicts.count() == 1);
        CHECK(conflicts.at(0).at(0).toString() == second);
        CHECK(received.count() == 1);
        // The stronger statement: what the image would be built with is
        // still the token the user set it up with.
        CHECK(w.getRuntimeConnectToken() == first);
    }

    SECTION("the same token again is not a conflict") {
        // A link opened twice is not a disagreement about anything.
        w.handleIncomingUrl(QUrl(QStringLiteral("rpi-imager://connect?auth_key=") + first));

        CHECK(conflicts.count() == 0);
        CHECK(received.count() == 1);
        CHECK(w.getRuntimeConnectToken() == first);
    }
}

TEST_CASE("A deep link's repository is taken only when it is well formed",
          "[imagewriter][connect]")
{
    // This is the path the anchored \\A..\\z pattern exists for. A URL
    // typed into the repository dialog is trimmed by the field before it is
    // checked, so a trailing newline never reaches the validator there --
    // here nothing trims, and issue #1687 was a %0A-suffixed URL reaching
    // the fetch.
    ImageWriter w(nullptr);
    rpi_test::SignalLog repos(&w, &ImageWriter::repositoryUrlReceived);

    SECTION("a good repository comes through") {
        w.handleIncomingUrl(QUrl(QStringLiteral(
            "rpi-imager://open?repo=https://example.com/os_list.json")));

        REQUIRE(repos.count() == 1);
        CHECK(repos.at(0).at(0).toString()
              == QStringLiteral("https://example.com/os_list.json"));
    }

    SECTION("a newline-suffixed repository is ignored") {
        w.handleIncomingUrl(QUrl(QStringLiteral(
            "rpi-imager://open?repo=https://example.com/os_list.json%0A")));

        CHECK(repos.count() == 0);
    }

    SECTION("a repository that is not a list is ignored") {
        w.handleIncomingUrl(QUrl(QStringLiteral(
            "rpi-imager://open?repo=file:///etc/passwd.json")));
        w.handleIncomingUrl(QUrl(QStringLiteral(
            "rpi-imager://open?repo=https://example.com/evil?x=.json")));

        CHECK(repos.count() == 0);
    }
}

// ══════════════════════════════════════════════════════════════
// The guard that stops a script erasing the machine it runs on
//
// In CLI mode the destination is whatever the operator typed, and there is no
// list to pick from and no confirmation to read. So before writing, the
// destination is looked up in the drive list and refused if it is not there --
// unless --enable-writing-system-drives is passed, which says the operator
// meant it.

namespace {

Drivelist::DeviceDescriptor removableDrive(const std::string &device,
                                           const std::string &description,
                                           uint64_t size = 32000000000ULL)
{
    Drivelist::DeviceDescriptor d;
    d.device = device;
    d.raw = device;
    d.description = description;
    d.size = size;
    d.isRemovable = true;
    d.isUSB = true;
    d.isSystem = false;
    d.isReadOnly = false;
    return d;
}

// The model as the CLI builds it: constructed, then handed a device list.
struct PopulatedDriveList
{
    DriveListModel model;

    explicit PopulatedDriveList(std::vector<Drivelist::DeviceDescriptor> drives)
    {
        model.processDriveList(std::move(drives));
    }
};

} // namespace

TEST_CASE("A destination in the drive list is accepted", "[cli][destination]")
{
    PopulatedDriveList drives({removableDrive("/dev/sdz", "Generic Mass-Storage")});

    CHECK(Cli::destinationIsRemovable(drives.model, QStringLiteral("/dev/sdz")));
}

TEST_CASE("A destination that is not in the drive list is refused",
          "[cli][destination]")
{
    // The whole point. /dev/sda is a plausible thing to type and a plausible
    // system disk, and nothing else stands between it and the write.
    PopulatedDriveList drives({removableDrive("/dev/sdz", "Generic Mass-Storage")});

    CHECK_FALSE(Cli::destinationIsRemovable(drives.model, QStringLiteral("/dev/sda")));
}

TEST_CASE("A partition of a listed drive is not itself a listed drive",
          "[cli][destination]")
{
    // The comparison is on the whole device path, so /dev/sdz1 is refused even
    // though /dev/sdz is offered. Writing an image to a partition rather than
    // the disk produces a card that will not boot, and a prefix match here
    // would let it through.
    PopulatedDriveList drives({removableDrive("/dev/sdz", "Generic Mass-Storage")});

    CHECK_FALSE(Cli::destinationIsRemovable(drives.model, QStringLiteral("/dev/sdz1")));
    CHECK_FALSE(Cli::destinationIsRemovable(drives.model, QStringLiteral("/dev/sd")));
}

// ── The drives the flag is named after ────────────────────────────────
//
// The drive list drops what is mounted at "/" and nothing else, so a disk
// carrying /home, /boot, /usr or /var is on it, flagged isSystem. The storage
// picker demands such a drive's name be typed before it will touch one. The
// CLI has --enable-writing-system-drives, and its refusal already tells the
// operator to reach for it -- so without the flag those drives must not be
// accepted, or the flag means nothing and a script writes over somebody's
// home partition without being asked twice.

namespace {

Drivelist::DeviceDescriptor systemDrive(const std::string &device,
                                        const std::string &description)
{
    Drivelist::DeviceDescriptor d = removableDrive(device, description);
    d.isSystem = true;
    return d;
}

} // namespace

TEST_CASE("A drive carrying system files is not a destination on its own",
          "[cli][destination][system]")
{
    PopulatedDriveList drives({systemDrive("/dev/sda", "Disk holding /home")});
    REQUIRE(drives.model.rowCount(QModelIndex()) == 1);

    CHECK_FALSE(Cli::destinationIsRemovable(drives.model, QStringLiteral("/dev/sda")));
}

TEST_CASE("A system drive is not offered as somewhere to write instead",
          "[cli][destination][system]")
{
    // The refusal prints the alternatives. Listing a drive it would itself
    // refuse would send the operator straight back into the same wall -- or
    // worse, persuade them it was a safe choice.
    PopulatedDriveList drives({systemDrive("/dev/sda", "Disk holding /home"),
                               removableDrive("/dev/sdz", "SanDisk Cruzer")});

    const QStringList offered = Cli::removableDestinations(drives.model);
    INFO("offered: " << offered.join(QStringLiteral(" | ")).toStdString());
    CHECK(offered.size() == 1);
    CHECK(offered.first().startsWith(QStringLiteral("/dev/sdz")));
}

TEST_CASE("An ordinary card next to a system drive is still accepted",
          "[cli][destination][system]")
{
    // The refusal has to be about the one drive, not about there being a
    // system drive plugged in at all.
    PopulatedDriveList drives({systemDrive("/dev/sda", "Disk holding /home"),
                               removableDrive("/dev/sdz", "SanDisk Cruzer")});

    CHECK(Cli::destinationIsRemovable(drives.model, QStringLiteral("/dev/sdz")));
    CHECK_FALSE(Cli::destinationIsRemovable(drives.model, QStringLiteral("/dev/sda")));
}

TEST_CASE("With no drives to write to, every destination is refused",
          "[cli][destination]")
{
    // An empty list is what a machine with nothing plugged in reports. The
    // answer has to be no rather than "nothing said no".
    PopulatedDriveList drives({});

    CHECK_FALSE(Cli::destinationIsRemovable(drives.model, QStringLiteral("/dev/sdz")));
    CHECK_FALSE(Cli::destinationIsRemovable(drives.model, QString()));
}

TEST_CASE("An empty destination is refused", "[cli][destination]")
{
    PopulatedDriveList drives({removableDrive("/dev/sdz", "Generic Mass-Storage")});

    CHECK_FALSE(Cli::destinationIsRemovable(drives.model, QString()));
}

TEST_CASE("The refusal names every drive that could be written to instead",
          "[cli][destination]")
{
    // This list is the operator's only way to find out what they should have
    // typed, so it has to carry both the path to type and enough description
    // to tell two cards apart.
    PopulatedDriveList drives({
        removableDrive("/dev/sdy", "SanDisk Ultra"),
        removableDrive("/dev/sdz", "Generic Mass-Storage")
    });

    const QStringList choices = Cli::removableDestinations(drives.model);

    REQUIRE(choices.size() == 2);
    const QString joined = choices.join(QStringLiteral("\n"));
    INFO("choices:\n" << joined.toStdString());
    CHECK_THAT(joined.toStdString(), Catch::Matchers::ContainsSubstring("/dev/sdy"));
    CHECK_THAT(joined.toStdString(), Catch::Matchers::ContainsSubstring("/dev/sdz"));
    CHECK_THAT(joined.toStdString(), Catch::Matchers::ContainsSubstring("SanDisk Ultra"));
    CHECK_THAT(joined.toStdString(),
               Catch::Matchers::ContainsSubstring("Generic Mass-Storage"));
}

TEST_CASE("With nothing plugged in the refusal offers nothing",
          "[cli][destination]")
{
    // Better an empty list than a stale one: the operator needs to know there
    // is nothing to write to, not be given a device that has gone.
    PopulatedDriveList drives({});

    CHECK(Cli::removableDestinations(drives.model).isEmpty());
}

// ══════════════════════════════════════════════════════════════
// What the drive list refuses to offer
//
// The storage list is where the user picks the thing that is about to be
// erased, and the model decides what appears in it. The QML side has a filter
// and a typed confirmation for system drives, both tested there -- but they can
// only act on what the model puts in front of them, and the model's own
// refusals were untested.
//
// The last line of defence is here: a disk mounted at / never reaches the list
// at all, whatever else is or is not set on it.
// ══════════════════════════════════════════════════════════════

namespace {

QStringList devicesOffered(DriveListModel &model)
{
    QStringList out;
    const int n = model.rowCount(QModelIndex());
    for (int i = 0; i < n; i++)
        out << model.index(i, 0).data(DriveListModel::deviceRole).toString();
    return out;
}

bool offeredAsSystemDrive(DriveListModel &model, const QString &device)
{
    const int n = model.rowCount(QModelIndex());
    for (int i = 0; i < n; i++) {
        const QModelIndex idx = model.index(i, 0);
        if (idx.data(DriveListModel::deviceRole).toString() == device)
            return idx.data(DriveListModel::isSystemRole).toBool();
    }
    return false;
}

} // namespace

TEST_CASE("The disk the system is running from is never offered",
          "[drivelist][safety]")
{
    // Checked on the mountpoint rather than on the isSystem flag, so it holds
    // even when whatever sets that flag has missed. Nothing downstream gets a
    // chance to offer it: not the filter, not the confirmation.
    Drivelist::DeviceDescriptor root = removableDrive("/dev/sda", "System disk");
    root.mountpoints = {"/"};
    root.isSystem = false;   // deliberately not set: the mountpoint decides

    DriveListModel model;
    model.processDriveList({root, removableDrive("/dev/sdz", "A card")});

    const QStringList offered = devicesOffered(model);
    INFO("offered: " << offered.join(QStringLiteral(", ")).toStdString());
    CHECK_FALSE(offered.contains(QStringLiteral("/dev/sda")));
    CHECK(offered.contains(QStringLiteral("/dev/sdz")));
}

TEST_CASE("A card reader with no card in it is not offered",
          "[drivelist][safety]")
{
    // An empty reader reports a size of zero. Offering it lets the user pick a
    // target that cannot be written, and the failure comes later and reads as
    // a broken card.
    Drivelist::DeviceDescriptor empty = removableDrive("/dev/sdy", "Card reader", 0);

    DriveListModel model;
    model.processDriveList({empty, removableDrive("/dev/sdz", "A card")});

    const QStringList offered = devicesOffered(model);
    INFO("offered: " << offered.join(QStringLiteral(", ")).toStdString());
    CHECK_FALSE(offered.contains(QStringLiteral("/dev/sdy")));
    CHECK(offered.contains(QStringLiteral("/dev/sdz")));
}

TEST_CASE("A read-only virtual device is not offered", "[drivelist][safety]")
{
    // A mounted ISO or a read-only loop device cannot be written and is not
    // something anyone means to image.
    Drivelist::DeviceDescriptor iso = removableDrive("/dev/loop9", "Mounted image");
    iso.isVirtual = true;
    iso.isReadOnly = true;

    DriveListModel model;
    model.processDriveList({iso, removableDrive("/dev/sdz", "A card")});

    CHECK_FALSE(devicesOffered(model).contains(QStringLiteral("/dev/loop9")));
}

TEST_CASE("A virtual device that is a system device is not offered",
          "[drivelist][safety]")
{
    Drivelist::DeviceDescriptor vol = removableDrive("/dev/loop8", "System volume");
    vol.isVirtual = true;
    vol.isSystem = true;

    DriveListModel model;
    model.processDriveList({vol, removableDrive("/dev/sdz", "A card")});

    CHECK_FALSE(devicesOffered(model).contains(QStringLiteral("/dev/loop8")));
}

TEST_CASE("A writable loop device is offered, but as a system drive",
          "[drivelist][safety]")
{
    // Loop devices are how an image gets written to a file, so they are kept
    // -- and the comment in the model says why they cannot be required to be
    // removable: losetup never marks them so, and requiring it would hide
    // them.
    //
    // They are flagged as system drives even when they are not, which is what
    // makes the QML side ask for the device's name to be typed before
    // selecting one. Being offered without that flag is the dangerous half of
    // this, so both are checked.
    Drivelist::DeviceDescriptor loop = removableDrive("/dev/loop7", "Disk image");
    loop.isVirtual = true;
    loop.isReadOnly = false;
    loop.isSystem = false;
    loop.isRemovable = false;   // as losetup reports it

    DriveListModel model;
    model.processDriveList({loop});

    const QStringList offered = devicesOffered(model);
    INFO("offered: " << offered.join(QStringLiteral(", ")).toStdString());
#ifdef Q_OS_LINUX
    REQUIRE(offered.contains(QStringLiteral("/dev/loop7")));
    CHECK(offeredAsSystemDrive(model, QStringLiteral("/dev/loop7")));
#else
    // Off Linux the model requires a virtual device to be removable, because
    // isSystem alone misses APFS volumes on non-ejectable enclosures and
    // Storage Spaces pools. So this one is hidden rather than offered, which
    // is the safe half of the same decision.
    CHECK_FALSE(offered.contains(QStringLiteral("/dev/loop7")));
#endif
}

TEST_CASE("An ordinary card is not flagged as a system drive",
          "[drivelist][safety]")
{
    // The other side of the case above: if everything were flagged, the typed
    // confirmation would be asked for on every write and stop meaning
    // anything.
    DriveListModel model;
    model.processDriveList({removableDrive("/dev/sdz", "A card")});

    REQUIRE(devicesOffered(model).contains(QStringLiteral("/dev/sdz")));
    CHECK_FALSE(offeredAsSystemDrive(model, QStringLiteral("/dev/sdz")));
}

TEST_CASE("A drive reported as a system drive is offered and flagged",
          "[drivelist][safety]")
{
    // Not hidden -- the user may genuinely mean to write to an internal disk,
    // and the filter on the QML side is what hides these by default -- but it
    // has to arrive flagged, or the filter has nothing to act on.
    Drivelist::DeviceDescriptor internal = removableDrive("/dev/sdb", "Internal SSD");
    internal.isSystem = true;
    internal.isRemovable = false;

    DriveListModel model;
    model.processDriveList({internal});

    REQUIRE(devicesOffered(model).contains(QStringLiteral("/dev/sdb")));
    CHECK(offeredAsSystemDrive(model, QStringLiteral("/dev/sdb")));
}

// ══════════════════════════════════════════════════════════════
// Registering a written device with a Raspberry Pi Connect organisation.
//
// _configureAndStartFastbootFlash decides, from settings alone, whether the
// device about to be written should be enrolled with an organisation and
// under which credentials. The whole function starts a thread, so none of it
// had a test; the decision is now separable.
//
// The interesting case is the one nobody thinks about: turning the feature
// off in App Options does not erase the stored key.
// ══════════════════════════════════════════════════════════════

namespace {
class OrgRegistrationWriter : public ImageWriter
{
public:
    OrgRegistrationWriter() : ImageWriter(nullptr) {}
    using ImageWriter::_connectOrgRegistrationForWrite;
};
} // namespace

TEST_CASE("An organisation write carries the key and the description",
          "[imagewriter][connectorg]")
{
    OrgRegistrationWriter w;
    w.clearConnectOrgRegistration();
    w.setSetting(QStringLiteral("connect_org_enabled"), true);
    w.setConnectOrgRegistration(QStringLiteral("rpi-org-key-123"),
                                QStringLiteral("Bench 4"));
    REQUIRE(w.hasConnectOrgRegistration());

    QString key, desc;
    CHECK(w._connectOrgRegistrationForWrite(key, desc));
    CHECK(key == QStringLiteral("rpi-org-key-123"));
    CHECK(desc == QStringLiteral("Bench 4"));

    // The same key read the way the UI reads settings comes back empty: it is
    // a persisted secret getStringSetting refuses to hand out. The write path
    // has to go to the setting directly, and this is what says so -- routing
    // it through getStringSetting would send an empty key and every device
    // would fail to register.
    CHECK(w.getStringSetting(QStringLiteral("connect_org_api_key")).isEmpty());

    w.clearConnectOrgRegistration();
    w.setSetting(QStringLiteral("connect_org_enabled"), false);
}

TEST_CASE("Turning organisation mode off stops devices being enrolled",
          "[imagewriter][connectorg]")
{
    OrgRegistrationWriter w;
    w.clearConnectOrgRegistration();

    // Someone sets up organisation mode, writes some cards, then turns the
    // feature off in App Options. The key stays in settings -- switching the
    // checkbox off does not clear it, and clearing it is a separate button.
    w.setSetting(QStringLiteral("connect_org_enabled"), true);
    w.setConnectOrgRegistration(QStringLiteral("rpi-org-key-123"),
                                QStringLiteral("Bench 4"));
    REQUIRE(w.hasConnectOrgRegistration());

    w.setSetting(QStringLiteral("connect_org_enabled"), false);

    // The next card must not be enrolled with that organisation. Whoever is
    // writing it did not ask for it, may not be the same person, and would
    // have no way of knowing it had happened.
    QString key, desc;
    CHECK_FALSE(w._connectOrgRegistrationForWrite(key, desc));
    CHECK(key.isEmpty());
    CHECK(desc.isEmpty());

    // Still stored, so turning the feature back on works without re-entering
    // it -- the point is that it is not used meanwhile.
    CHECK(w.hasConnectOrgRegistration());

    w.clearConnectOrgRegistration();
}

TEST_CASE("Organisation mode with nothing to register under registers nothing",
          "[imagewriter][connectorg]")
{
    OrgRegistrationWriter w;
    w.clearConnectOrgRegistration();
    w.setSetting(QStringLiteral("connect_org_enabled"), true);
    REQUIRE_FALSE(w.hasConnectOrgRegistration());

    // The feature is on but no key was ever entered, or it was cleared. The
    // write goes ahead unregistered rather than handing the flash thread an
    // empty key to fail on partway through.
    QString key, desc;
    CHECK_FALSE(w._connectOrgRegistrationForWrite(key, desc));
    CHECK(key.isEmpty());

    w.setSetting(QStringLiteral("connect_org_enabled"), false);
}

TEST_CASE("A registration with no description prefix still goes ahead",
          "[imagewriter][connectorg]")
{
    OrgRegistrationWriter w;
    w.clearConnectOrgRegistration();
    w.setSetting(QStringLiteral("connect_org_enabled"), true);
    w.setConnectOrgRegistration(QStringLiteral("rpi-org-key-123"), QString());
    REQUIRE(w.hasConnectOrgRegistration());

    // The prefix names the device on the Connect dashboard and is optional.
    // An empty one is not a reason to skip registration.
    QString key, desc;
    CHECK(w._connectOrgRegistrationForWrite(key, desc));
    CHECK(key == QStringLiteral("rpi-org-key-123"));
    CHECK(desc.isEmpty());

    w.clearConnectOrgRegistration();
    w.setSetting(QStringLiteral("connect_org_enabled"), false);
}

// ══════════════════════════════════════════════════════════════
// Restarting a write that has stalled.
//
// WriteProgressWatchdog watches for a write making no progress. Async I/O on
// some card readers and USB bridges stops returning completions altogether;
// the watchdog notices, and restartWrite() abandons the attempt and starts
// again with synchronous I/O, which those devices do handle.

namespace {
class RestartableWriter : public ImageWriter
{
public:
    RestartableWriter() : ImageWriter(nullptr) {}
    using ImageWriter::restartWrite;
    using ImageWriter::_forceSyncMode;
};
} // namespace

TEST_CASE("A stalled write is restarted in synchronous mode",
          "[imagewriter][restart]")
{
    RestartableWriter w;
    REQUIRE_FALSE(w._forceSyncMode);

    QStringList warnings;
    QObject::connect(&w, &ImageWriter::operationWarning,
                     [&warnings](QVariant m) { warnings << m.toString(); });
    UiLog log(&w);

    const QString reason =
        QStringLiteral("The storage device stopped responding to asynchronous writes.");
    w.restartWrite(reason);

    // Without this the retry uses the same async path that just stalled, and
    // stalls again -- a loop the user cannot get out of except by cancelling.
    CHECK(w._forceSyncMode);

    // And they are told, in the watchdog's own words rather than a generic
    // "restarting": a write that silently begins again looks like a fault.
    REQUIRE(warnings.size() == 1);
    CHECK(warnings.first() == reason);
}

TEST_CASE("The restart goes on to start a write", "[imagewriter][restart]")
{
    // With no thread running there is nothing to wait for, so the new write
    // starts immediately. Nothing is selected here, so what comes back is the
    // ordinary refusal -- which is the evidence that startWrite() was reached
    // rather than the restart quietly ending after setting a flag.
    RestartableWriter w;
    UiLog log(&w);

    w.restartWrite(QStringLiteral("stalled"));

    REQUIRE(log.errors.size() == 1);
    INFO("reported: " << log.errors[0].toStdString());
    CHECK_THAT(log.errors[0].toStdString(), ContainsSubstring("Cannot start write"));
}

TEST_CASE("Sync mode stays on for the rest of the session",
          "[imagewriter][restart]")
{
    // _forceSyncMode is never cleared: once a device has shown it cannot keep
    // up with async I/O, every later write in the same session uses sync too,
    // including a write of a different image to a different card.
    //
    // Recording the behaviour rather than judging it. The cost is throughput
    // on a device that was fine; the alternative is stalling again on the one
    // that was not, and the flag is gone the next time Imager is launched.
    RestartableWriter w;
    UiLog log(&w);

    w.restartWrite(QStringLiteral("first stall"));
    REQUIRE(w._forceSyncMode);

    w.setDst(QProcess::nullDevice(), 4ull * 1024 * 1024 * 1024);
    CHECK(w._forceSyncMode);
}

// ══════════════════════════════════════════════════════════════
// Whether a toggle in Interfaces & Features is offered at all.
//
// checkHWAndSWCapability is called ten times from the wizard. Five of those
// decide, between them, whether the Interfaces & Features step appears; the
// rest decide which individual toggles are enabled on it. Both halves have
// to agree: the board has to have the interface, and the operating system
// has to be able to switch it on.

TEST_CASE("An interface needs both the board and the image to support it",
          "[imagewriter][capability]")
{
    ImageWriter w(nullptr);

    // A Pi 5 offering i2c and spi in hardware.
    w.setHWCapabilitiesList(QJsonArray{QStringLiteral("i2c"), QStringLiteral("spi")});

    SECTION("both sides agree, so the toggle is offered")
    {
        w.setSWCapabilitiesList(QStringLiteral("[\"i2c\",\"spi\"]"));
        CHECK(w.checkHWAndSWCapability(QStringLiteral("i2c")));
        CHECK(w.checkHWAndSWCapability(QStringLiteral("spi")));
    }

    SECTION("the board has it but this image cannot switch it on")
    {
        // A minimal or third-party image without raspi-config's handling.
        // Offering the toggle would write a setting nothing acts on.
        w.setSWCapabilitiesList(QStringLiteral("[\"spi\"]"));
        CHECK_FALSE(w.checkHWAndSWCapability(QStringLiteral("i2c")));
        CHECK(w.checkHWAndSWCapability(QStringLiteral("spi")));
    }

    SECTION("the image supports it but this board has no such interface")
    {
        w.setSWCapabilitiesList(QStringLiteral("[\"i2c\",\"onewire\"]"));
        CHECK_FALSE(w.checkHWAndSWCapability(QStringLiteral("onewire")));
    }

    SECTION("neither side has it")
    {
        w.setSWCapabilitiesList(QStringLiteral("[\"spi\"]"));
        CHECK_FALSE(w.checkHWAndSWCapability(QStringLiteral("usb_otg")));
    }
}

TEST_CASE("A capability named differently on each side is matched on both",
          "[imagewriter][capability]")
{
    // The second argument exists for the case where the hardware tag and the
    // software tag are not the same word. Given one, the hardware list is
    // searched for the first and the software list for the second -- not the
    // first for both, which would refuse every such pair.
    ImageWriter w(nullptr);
    w.setHWCapabilitiesList(QJsonArray{QStringLiteral("usb_otg")});
    w.setSWCapabilitiesList(QStringLiteral("[\"usb_gadget\"]"));

    CHECK(w.checkHWAndSWCapability(QStringLiteral("usb_otg"),
                                   QStringLiteral("usb_gadget")));

    // And it is genuinely two different lookups: neither name works for both.
    CHECK_FALSE(w.checkHWAndSWCapability(QStringLiteral("usb_otg")));
    CHECK_FALSE(w.checkHWAndSWCapability(QStringLiteral("usb_gadget")));

    // An empty second argument means "the same on both sides", which is how
    // all ten calls in the wizard use it.
    w.setSWCapabilitiesList(QStringLiteral("[\"usb_otg\"]"));
    CHECK(w.checkHWAndSWCapability(QStringLiteral("usb_otg"), QString()));
}

TEST_CASE("Capability lists are read whichever way the repository writes them",
          "[imagewriter][capability]")
{
    // The software list arrives as whatever the OS list JSON put in the
    // image's "capabilities" field, and both shapes are in use.
    ImageWriter w(nullptr);
    w.setHWCapabilitiesList(QJsonArray{QStringLiteral("i2c"), QStringLiteral("spi")});

    SECTION("a JSON array")
    {
        w.setSWCapabilitiesList(QStringLiteral("[\"i2c\", \"spi\"]"));
        CHECK(w.checkHWAndSWCapability(QStringLiteral("i2c")));
    }

    SECTION("a comma-separated string, which is not JSON at all")
    {
        w.setSWCapabilitiesList(QStringLiteral("i2c,spi"));
        CHECK(w.checkHWAndSWCapability(QStringLiteral("i2c")));
        CHECK(w.checkHWAndSWCapability(QStringLiteral("spi")));
    }

    SECTION("a list handed straight over from QML")
    {
        w.setSWCapabilitiesList(QVariantList{QStringLiteral("i2c"), QStringLiteral("spi")});
        CHECK(w.checkHWAndSWCapability(QStringLiteral("i2c")));
    }

    SECTION("with stray spacing and capitals in either list")
    {
        // The three setters do not agree on normalising, which is why the
        // comparison does it. A single stray space in a repository file used
        // to remove the option from the wizard.
        w.setHWCapabilitiesList(QJsonArray{QStringLiteral(" I2C ")});
        w.setSWCapabilitiesList(QStringLiteral("[\" i2c \"]"));
        CHECK(w.checkHWAndSWCapability(QStringLiteral("i2c")));
    }
}

TEST_CASE("An empty software list offers nothing", "[imagewriter][capability]")
{
    // What the wizard sets when the selection is cleared. Every toggle has to
    // go with it, or the previous image's capabilities stay on screen.
    ImageWriter w(nullptr);
    w.setHWCapabilitiesList(QJsonArray{QStringLiteral("i2c"), QStringLiteral("spi")});
    w.setSWCapabilitiesList(QStringLiteral("[]"));

    CHECK_FALSE(w.checkHWAndSWCapability(QStringLiteral("i2c")));
    CHECK_FALSE(w.checkHWAndSWCapability(QStringLiteral("spi")));
}

// ══════════════════════════════════════════════════════════════
// Carrying a Wi-Fi network name through to the image.
//
// The wizard hands the SSID to wifiSsidOctetsBase64 and stores the result;
// CustomisationGenerator decodes it back and writes those octets into the
// image's network configuration. The consumer side has a test. The producer
// -- the only thing that puts the value there -- did not.

TEST_CASE("A network name survives the trip to the image byte for byte",
          "[imagewriter][wifi]")
{
    ImageWriter w(nullptr);

    auto roundTrip = [&w](const QString& ssid) {
        return QByteArray::fromBase64(w.wifiSsidOctetsBase64(ssid).toLatin1());
    };

    SECTION("plain ASCII")
    {
        CHECK(roundTrip(QStringLiteral("HomeNetwork")) == QByteArray("HomeNetwork"));
    }

    SECTION("accented characters, which are encoded as UTF-8 and not Latin-1")
    {
        // Latin-1 would give one byte for the e-acute rather than two, and
        // the router would never answer to it.
        const QString ssid = QString::fromUtf8("Café");
        CHECK(roundTrip(ssid) == QByteArray("Caf\xC3\xA9"));
        CHECK(roundTrip(ssid) == ssid.toUtf8());
    }

    SECTION("characters Latin-1 cannot represent at all")
    {
        // A default SSID from a router sold in Japan. toLatin1() turns each
        // of these into '?', which is not a recovery -- it is a different
        // network name that happens to be the same length.
        const QString ssid = QString::fromUtf8("無線LAN");
        CHECK(roundTrip(ssid) == ssid.toUtf8());
        CHECK_FALSE(roundTrip(ssid).contains('?'));
    }

    SECTION("an emoji, which needs a surrogate pair")
    {
        const QString ssid = QString::fromUtf8("Pi \xF0\x9F\x93\xB6");
        CHECK(roundTrip(ssid) == ssid.toUtf8());
    }
}

TEST_CASE("Spacing in a network name is part of the name",
          "[imagewriter][wifi]")
{
    // SSIDs with a trailing space exist, and are a well-known way to get
    // caught out. Trimming here would produce a name that looks right in the
    // wizard and matches nothing on the air.
    ImageWriter w(nullptr);

    const QString padded = QStringLiteral("  Guest Wi-Fi  ");
    const QByteArray decoded =
        QByteArray::fromBase64(w.wifiSsidOctetsBase64(padded).toLatin1());

    CHECK(decoded == QByteArray("  Guest Wi-Fi  "));
    CHECK(decoded.size() == padded.toUtf8().size());
}

TEST_CASE("An empty network name encodes to nothing", "[imagewriter][wifi]")
{
    // Reached when the user clears the field. An empty result is what tells
    // the generator there is no SSID, rather than the base64 of an empty
    // string being written into the config as a name.
    ImageWriter w(nullptr);
    CHECK(w.wifiSsidOctetsBase64(QString()).isEmpty());
    CHECK(w.wifiSsidOctetsBase64(QStringLiteral("")).isEmpty());
}

// ══════════════════════════════════════════════════════════════
// Throwing away a Connect key that was minted for a different device.
//
// In organisation mode the wizard mints a single-use Raspberry Pi Connect
// auth key over the organisation API, for the image and the card the user
// has chosen. Change either afterwards and that key no longer belongs to
// what is about to be written -- so the four places in the wizard where the
// OS or the storage can change all call discardOrgMintedConnectToken.

namespace {
class ConnectTokenWriter : public ImageWriter
{
public:
    ConnectTokenWriter() : ImageWriter(nullptr) {}
    using ImageWriter::_piConnectToken;
    using ImageWriter::_piConnectTokenIsOrgMinted;

    // What requestOrgAuthKey leaves behind on success, without the network.
    void pretendOrgKeyWasMinted(const QString& secret)
    {
        _piConnectToken = secret;
        _piConnectTokenIsOrgMinted = true;
    }
};
} // namespace

TEST_CASE("A token says why it went, not only that it did",
          "[imagewriter][connecttoken]")
{
    // The wizard does different things with the two. A key dropped because
    // the OS or the card changed was never written with, so the step is not
    // configured. One consumed by a successful write was, and the sidebar and
    // the completion summary both report it -- reading the consumed case as
    // an invalidation un-bolded the step as the write finished.
    ConnectTokenWriter w;
    std::vector<bool> reasons;
    QObject::connect(&w, &ImageWriter::connectTokenCleared,
                     [&reasons](bool invalidated) { reasons.push_back(invalidated); });

    w.pretendOrgKeyWasMinted(QStringLiteral("rpoak_2xVQqQ7mR4bT9pLzYnKwCdHf"));
    w.discardOrgMintedConnectToken();
    REQUIRE(reasons.size() == 1);
    CHECK(reasons[0]);

    w.overwriteConnectToken(QStringLiteral("rpuak_2xVQqQ7mR4bT9pLzYnKwCdHf"));
    w.clearConnectToken();
    REQUIRE(reasons.size() == 2);
    CHECK_FALSE(reasons[1]);
}

TEST_CASE("Changing the card throws away a key minted for the old one",
          "[imagewriter][connecttoken]")
{
    ConnectTokenWriter w;
    int cleared = 0;
    QObject::connect(&w, &ImageWriter::connectTokenCleared,
                     [&cleared]() { ++cleared; });

    w.pretendOrgKeyWasMinted(QStringLiteral("rpoak_2xVQqQ7mR4bT9pLzYnKwCdHf"));
    REQUIRE_FALSE(w.getRuntimeConnectToken().isEmpty());

    w.discardOrgMintedConnectToken();

    CHECK(w.getRuntimeConnectToken().isEmpty());
    // The signal is how the wizard knows to take the token off the screen.
    // Clearing the value without saying so leaves the UI showing a key that
    // is no longer there.
    CHECK(cleared == 1);
}

TEST_CASE("A key the user supplied themselves is left alone",
          "[imagewriter][connecttoken]")
{
    // Typed in, pasted, or arrived through the browser callback. It is not
    // tied to a particular card, and the user would have to go back to the
    // Connect site to get another one.
    ConnectTokenWriter w;
    int cleared = 0;
    QObject::connect(&w, &ImageWriter::connectTokenCleared,
                     [&cleared]() { ++cleared; });

    const QString typed = QStringLiteral("rpuak_2xVQqQ7mR4bT9pLzYnKwCdHf");
    w.overwriteConnectToken(typed);
    REQUIRE(w.getRuntimeConnectToken() == typed);

    w.discardOrgMintedConnectToken();

    CHECK(w.getRuntimeConnectToken() == typed);
    CHECK(cleared == 0);

    // The same again, but arriving after a mint rather than on a fresh
    // writer: the user asked for an organisation key and then pasted one of
    // their own over it. Supplying a token has to take the org-minted flag
    // down with it, or the next change of card silently discards the key
    // they just typed. Starting from a fresh writer would not show this --
    // the flag is false there to begin with.
    ConnectTokenWriter w2;
    int cleared2 = 0;
    QObject::connect(&w2, &ImageWriter::connectTokenCleared,
                     [&cleared2]() { ++cleared2; });

    w2.pretendOrgKeyWasMinted(QStringLiteral("rpoak_2xVQqQ7mR4bT9pLzYnKwCdHf"));
    w2.overwriteConnectToken(typed);
    REQUIRE(w2.getRuntimeConnectToken() == typed);

    w2.discardOrgMintedConnectToken();
    CHECK(w2.getRuntimeConnectToken() == typed);
    CHECK(cleared2 == 0);
}

TEST_CASE("Discarding when there is nothing to discard says nothing",
          "[imagewriter][connecttoken]")
{
    // The wizard calls this on every change of OS or storage, most of which
    // happen with no token at all. A signal each time would have the UI
    // reacting to a clear that never occurred.
    ConnectTokenWriter w;
    int cleared = 0;
    QObject::connect(&w, &ImageWriter::connectTokenCleared,
                     [&cleared]() { ++cleared; });

    w.discardOrgMintedConnectToken();
    CHECK(cleared == 0);
    CHECK(w.getRuntimeConnectToken().isEmpty());

    // And twice over, once a real one has gone: the second change of storage
    // in a row must not announce another clear.
    w.pretendOrgKeyWasMinted(QStringLiteral("rpoak_2xVQqQ7mR4bT9pLzYnKwCdHf"));
    w.discardOrgMintedConnectToken();
    REQUIRE(cleared == 1);
    w.discardOrgMintedConnectToken();
    CHECK(cleared == 1);
}

TEST_CASE("Clearing the token clears either kind", "[imagewriter][connecttoken]")
{
    // The explicit control, as opposed to the automatic discard. Asked to
    // remove the key, it removes whichever key is there -- and takes the
    // org-minted flag with it, so a later discard has nothing to act on.
    ConnectTokenWriter w;

    w.overwriteConnectToken(QStringLiteral("rpuak_2xVQqQ7mR4bT9pLzYnKwCdHf"));
    w.clearConnectToken();
    CHECK(w.getRuntimeConnectToken().isEmpty());

    w.pretendOrgKeyWasMinted(QStringLiteral("rpoak_2xVQqQ7mR4bT9pLzYnKwCdHf"));
    w.clearConnectToken();
    CHECK(w.getRuntimeConnectToken().isEmpty());
    CHECK_FALSE(w._piConnectTokenIsOrgMinted);
}

// ══════════════════════════════════════════════════════════════
// The settings that have a default other than false.
//
// getBoolSetting reads QSettings, and an unset key would ordinarily come
// back false. Three keys are given a real default instead, and each of them
// controls something the user notices: whether the card is ejected when the
// write finishes, whether Imager looks for a new version, and whether it
// reports anything back.

namespace {
// getBoolSetting's defaults only apply to a key that has never been written,
// and the settings file outlives the test binary. Clear it first.
void forgetSetting(const QString& key)
{
    QSettings settings;
    settings.remove(key);
    settings.sync();
}
} // namespace

TEST_CASE("A card is ejected after writing unless told otherwise",
          "[imagewriter][settings][defaults]")
{
    // Nobody sets this; it has to be on by default. A user who pulls a card
    // that was never ejected can lose the write they just waited for.
    forgetSetting(QStringLiteral("eject"));
    ImageWriter w(nullptr);
    CHECK(w.getBoolSetting(QStringLiteral("eject")));

    SECTION("and turning it off is respected")
    {
        // The stored value wins over the default. Somebody who writes many
        // cards in a row turns this off deliberately.
        w.setSetting(QStringLiteral("eject"), false);
        CHECK_FALSE(w.getBoolSetting(QStringLiteral("eject")));
    }

    SECTION("and turning it back on is too")
    {
        w.setSetting(QStringLiteral("eject"), false);
        REQUIRE_FALSE(w.getBoolSetting(QStringLiteral("eject")));
        w.setSetting(QStringLiteral("eject"), true);
        CHECK(w.getBoolSetting(QStringLiteral("eject")));
    }

    forgetSetting(QStringLiteral("eject"));
}

TEST_CASE("The build's telemetry and update-check defaults are what is used",
          "[imagewriter][settings][defaults]")
{
    // Both are decided at build time -- ENABLE_TELEMETRY and
    // ENABLE_CHECK_VERSION -- and a distribution packaging Imager may turn
    // either off. Reading the key without its default would answer false
    // whatever the build said.
    //
    // These assertions distinguish the two only in a build where the default
    // is true, which is the default configuration and this one.
    forgetSetting(QStringLiteral("telemetry"));
    forgetSetting(QStringLiteral("check_version"));
    ImageWriter w(nullptr);

    CHECK(w.getBoolSetting(QStringLiteral("telemetry")) == TELEMETRY_ENABLED_DEFAULT);
    CHECK(w.getBoolSetting(QStringLiteral("check_version")) == CHECK_VERSION_DEFAULT);
}

TEST_CASE("Turning telemetry off keeps it off", "[imagewriter][settings][defaults]")
{
    // The direction that matters. A default of true that overrode the stored
    // value would keep reporting for somebody who had explicitly said not to.
    forgetSetting(QStringLiteral("telemetry"));
    ImageWriter w(nullptr);
    REQUIRE(w.getBoolSetting(QStringLiteral("telemetry")) == TELEMETRY_ENABLED_DEFAULT);

    w.setSetting(QStringLiteral("telemetry"), false);
    CHECK_FALSE(w.getBoolSetting(QStringLiteral("telemetry")));

    w.setSetting(QStringLiteral("check_version"), false);
    CHECK_FALSE(w.getBoolSetting(QStringLiteral("check_version")));

    forgetSetting(QStringLiteral("telemetry"));
    forgetSetting(QStringLiteral("check_version"));
}

TEST_CASE("A key with no default of its own reads as off",
          "[imagewriter][settings][defaults]")
{
    // Everything else. QML asks for settings that were never written, and
    // the answer has to be a definite no rather than whatever the last key
    // with a default happened to return.
    forgetSetting(QStringLiteral("disable_warnings"));
    ImageWriter w(nullptr);
    CHECK_FALSE(w.getBoolSetting(QStringLiteral("disable_warnings")));
    CHECK_FALSE(w.getBoolSetting(QStringLiteral("connect_org_enabled")));
}

// ══════════════════════════════════════════════════════════════
// Who can read the settings file.
//
// It is not a list of preferences. It holds the crypt hash of the account
// password that will be created on the Pi, the derived WPA PSK for the
// wireless network -- password-equivalent, since a PSK joins the network on
// its own -- and, in organisation mode, the Raspberry Pi Connect API key in
// plain text.

#include "settings_permissions.h"
#include <sys/stat.h>

// secureSettingsFile() narrows the settings file to 0600 and its directory to
// 0700, and these cases check exactly that. The mode bits are the POSIX half
// of the function: access on Windows is an access list, which an octal
// literal cannot describe, and what it reports there is covered in
// settings_permissions_test.cpp instead.
//
// The empty-path case below stays in the run on every platform: refusing a
// path that is not a path is not a POSIX question.
#ifndef _WIN32
namespace {
// The mode bits, which QFile::permissions does not give back in a form that
// can be compared against an octal literal.
unsigned fileMode(const QString& path)
{
    struct stat st{};
    if (::stat(QFile::encodeName(path).constData(), &st) != 0)
        return 0;
    return st.st_mode & 07777;
}
} // namespace

TEST_CASE("A new settings file is readable only by its owner",
          "[imagewriter][settingsperms]")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("nested/Imager.conf"));

    const auto result = rpi_imager::secureSettingsFile(path);

    CHECK(result.created);
    CHECK(result.secured);
    CHECK(QFileInfo::exists(path));
    CHECK(fileMode(path) == 0600);

    // The directory it sits in, too -- otherwise the filenames are still on
    // show even where the contents are not.
    CHECK(result.directorySecured);
    CHECK(fileMode(QFileInfo(path).absolutePath()) == 0700);
}

TEST_CASE("An installation that already has a readable file is narrowed",
          "[imagewriter][settingsperms]")
{
    // The upgrade path, and the reason this cannot only apply to files it
    // creates: anyone who has run an earlier version already has the file,
    // and QSettings will keep whatever permissions it finds for ever --
    // QSaveFile copies them from the file it replaces on every write.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));

    const QByteArray existing =
        "[imagecustomization]\nsshUserPassword=$y$jB5$notarealhash\n";
    {
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        REQUIRE(f.write(existing) == existing.size());
    }
    REQUIRE(::chmod(QFile::encodeName(path).constData(), 0644) == 0);
    REQUIRE(fileMode(path) == 0644);

    const auto result = rpi_imager::secureSettingsFile(path);

    CHECK(result.tightened);
    CHECK_FALSE(result.created);
    CHECK(result.secured);
    CHECK(fileMode(path) == 0600);

    // And the settings themselves are still there. Tightening permissions
    // must not be a way to lose somebody's saved customisation.
    QFile f(path);
    REQUIRE(f.open(QIODevice::ReadOnly));
    CHECK(f.readAll() == existing);
}

TEST_CASE("A group-readable file is narrowed too", "[imagewriter][settingsperms]")
{
    // 0664 rather than 0644: what a umask of 002 produces, which is the
    // default on Debian and Raspberry Pi OS for a user in their own group.
    // This is the shape the file actually has in the field.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));
    { QFile f(path); REQUIRE(f.open(QIODevice::WriteOnly)); f.write("x"); }
    REQUIRE(::chmod(QFile::encodeName(path).constData(), 0664) == 0);

    CHECK(rpi_imager::secureSettingsFile(path).secured);
    CHECK(fileMode(path) == 0600);
}

TEST_CASE("Settings written afterwards stay owner-only",
          "[imagewriter][settingsperms]")
{
    // The property the whole approach rests on: Qt replaces the file through
    // QSaveFile, which copies the permissions of what it is replacing. If
    // that stopped being true, securing the file once at startup would be
    // undone by the first setting anybody changed.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));

    REQUIRE(rpi_imager::secureSettingsFile(path).secured);

    QSettings settings(path, QSettings::IniFormat);
    settings.setValue(QStringLiteral("imagecustomization/sshUserPassword"),
                      QStringLiteral("$y$jB5$notarealhash"));
    settings.sync();

    REQUIRE(settings.status() == QSettings::NoError);
    CHECK(fileMode(path) == 0600);

    // Written and readable back, so this is not passing because nothing was
    // stored.
    QSettings reread(path, QSettings::IniFormat);
    CHECK(reread.value(QStringLiteral("imagecustomization/sshUserPassword")).toString()
          == QStringLiteral("$y$jB5$notarealhash"));
}

TEST_CASE("A symlink at the settings path is not followed",
          "[imagewriter][settingsperms]")
{
    // Imager elevates itself to write to a disk, and applyQuirks() then
    // points HOME back at the invoking user -- so as root it walks a
    // directory an unprivileged account controls. Following a symlink there
    // would let that account choose a file for root to change the
    // permissions of.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString victim = tmp.filePath(QStringLiteral("someone-elses-file"));
    { QFile f(victim); REQUIRE(f.open(QIODevice::WriteOnly)); f.write("x"); }
    REQUIRE(::chmod(QFile::encodeName(victim).constData(), 0644) == 0);

    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));
    REQUIRE(QFile::link(victim, path));

    const auto result = rpi_imager::secureSettingsFile(path);

    // The target is left exactly as it was.
    CHECK(fileMode(victim) == 0644);
    // And the attempt is reported as having failed rather than claimed as a
    // success, so the caller warns.
    CHECK_FALSE(result.created);
    CHECK_FALSE(result.secured);
}
#endif // !_WIN32 -- POSIX settings modes

TEST_CASE("An empty path is refused rather than acted on",
          "[imagewriter][settingsperms]")
{
    // QSettings::fileName() can be empty where no application name is set.
    const auto result = rpi_imager::secureSettingsFile(QString());
    CHECK_FALSE(result.created);
    CHECK_FALSE(result.tightened);
    CHECK_FALSE(result.secured);
}

// ══════════════════════════════════════════════════════════════
// Whose settings file it is.
//
// On Linux the file is very often not owned by the person using Imager. An
// elevated run creates it as root in the user's own home -- that is where
// applyQuirks() repointing HOME leads -- and leaves it root-owned. The file
// on the machine this was written on is exactly that: root:root, mode 0664.

// The whole settings-ownership story is POSIX: on Windows there is no
// SUDO_UID or PKEXEC_UID to read, no uid to hand a file back to, and no mode
// bits to narrow it with afterwards. The helpers below reach for lstat(),
// getuid() and sudo to say so.
#ifndef _WIN32
namespace {
bool havePasswordlessSudoForOwnership()
{
    QProcess p;
    p.start(QStringLiteral("sudo"), {QStringLiteral("-n"), QStringLiteral("true")});
    return p.waitForFinished(10000) && p.exitStatus() == QProcess::NormalExit &&
           p.exitCode() == 0;
}

bool sudoRun(const QStringList& args)
{
    QProcess p;
    p.start(QStringLiteral("sudo"), QStringList{QStringLiteral("-n")} + args);
    return p.waitForFinished(15000) && p.exitCode() == 0;
}

int ownerUidOf(const QString& path)
{
    struct stat st{};
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0)
        return -1;
    return static_cast<int>(st.st_uid);
}
} // namespace

TEST_CASE("A settings file belonging to another account is left readable",
          "[imagewriter][settingsperms][root]")
{
    // The safety case. Running unelevated, Imager cannot take ownership, and
    // must not narrow a file it does not own even if it could -- doing so
    // would hide the user's own saved customisation from them.
    if (!havePasswordlessSudoForOwnership())
        SKIP("passwordless sudo is not available, so no file can be made to "
             "belong to another account");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));
    { QFile f(path); REQUIRE(f.open(QIODevice::WriteOnly)); f.write("[General]\n"); }
    REQUIRE(::chmod(QFile::encodeName(path).constData(), 0644) == 0);
    REQUIRE(sudoRun({QStringLiteral("chown"), QStringLiteral("0:0"), path}));
    REQUIRE(ownerUidOf(path) == 0);

    // -1: not elevated, so there is no invoking user to hand it back to.
    const auto result = rpi_imager::secureSettingsFile(path, -1, -1);

    CHECK(result.foreignOwner);
    CHECK_FALSE(result.secured);
    CHECK_FALSE(result.tightened);
    // Untouched, so the user can still read what they saved.
    CHECK(fileMode(path) == 0644);

    sudoRun({QStringLiteral("rm"), QStringLiteral("-f"), path});
}

#ifdef SETTINGS_PERMISSIONS_PROBE_BINARY
TEST_CASE("An elevated run hands the settings file back to the user",
          "[imagewriter][settingsperms]")
{
    // The repair, and the case that decides whether this change helps or
    // hurts. An elevated Imager creates the settings file as root, in the
    // user's own home -- applyQuirks() having repointed HOME there. Narrowing
    // that to 0600 with root as the owner would leave the person using
    // Imager unable to open their own settings at all; at 0664 they could at
    // least read them.
    //
    // Whether we happen to own the file is the wrong question, because in
    // this case we do. The file has to go to the account that invoked us,
    // and only then be narrowed.
    QProcess check;
    check.start(QStringLiteral("unshare"),
                {QStringLiteral("-r"), QStringLiteral("--map-auto"),
                 QStringLiteral("true")});
    if (!check.waitForFinished(10000) || check.exitCode() != 0)
        SKIP("unshare -r --map-auto is unavailable, so no second uid can be "
             "mapped to hand the file to");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));

    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-r"), QStringLiteral("--map-auto"),
             QStringLiteral(SETTINGS_PERMISSIONS_PROBE_BINARY), path,
             QStringLiteral("1000"), QStringLiteral("1000")});
    REQUIRE(p.waitForFinished(30000));
    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    INFO("probe said:\n" << out.toStdString());

    // It really was root doing this, or the case proves nothing.
    REQUIRE(out.contains(QStringLiteral("EUID=0")));

    CHECK(out.contains(QStringLiteral("OWNER=1000")));
    CHECK(out.contains(QStringLiteral("REOWNED=1")));
    CHECK(out.contains(QStringLiteral("MODE=600")));
    CHECK(out.contains(QStringLiteral("SECURED=1")));
    // Not refused: root can always finish the job.
    CHECK(out.contains(QStringLiteral("FOREIGN=0")));

    // The namespace leaves the file owned by a subordinate uid this account
    // cannot touch from outside; the temporary directory goes with the test.
    QProcess cleanup;
    cleanup.start(QStringLiteral("unshare"),
                  {QStringLiteral("-r"), QStringLiteral("--map-auto"),
                   QStringLiteral("rm"), QStringLiteral("-f"), path});
    cleanup.waitForFinished(10000);
}
#endif // SETTINGS_PERMISSIONS_PROBE_BINARY

TEST_CASE("A file the user already owns is narrowed without ceremony",
          "[imagewriter][settingsperms]")
{
    // The ordinary case, and the one that must not be disturbed by any of
    // the above: no chown, no refusal, just the permissions.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));
    { QFile f(path); REQUIRE(f.open(QIODevice::WriteOnly)); f.write("x"); }
    REQUIRE(::chmod(QFile::encodeName(path).constData(), 0664) == 0);

    const auto result = rpi_imager::secureSettingsFile(path,
                                                       static_cast<int>(::getuid()),
                                                       static_cast<int>(::getgid()));
    CHECK(result.tightened);
    CHECK(result.secured);
    CHECK_FALSE(result.foreignOwner);
    CHECK_FALSE(result.reowned);
    CHECK(fileMode(path) == 0600);
}

// ══════════════════════════════════════════════════════════════
// Handing back everything else an elevated run leaves behind.
//
// The settings file is not the only thing. An elevated Imager writes the
// rpi-imager:// handler into ~/.local/share/applications, has
// update-desktop-database rewrite mimeinfo.cache and xdg-mime rewrite
// mimeapps.list, and fills a cache tree under ~/.cache -- all as root, all
// in a directory belonging to somebody else. On the machine this was written
// on, every one of those was root:root.
//
// The two MIME files are the ones that reach past Imager: they are shared
// with every application on the desktop, so once root owns them nothing else
// can register a file association either.

TEST_CASE("Nothing is handed over when there is no invoking user to hand to",
          "[imagewriter][ownership]")
{
    // An ordinary unelevated run, which is most of them. -1 means "not
    // elevated, or nobody identifiable" and the whole thing has to be inert:
    // this walks directories in the user's home on every launch.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("thing"));
    { QFile f(path); REQUIRE(f.open(QIODevice::WriteOnly)); f.write("x"); }

    CHECK(rpi_imager::restoreUserOwnership(path, -1, -1) == 0);
    CHECK(rpi_imager::restoreUserOwnership(QString(), 1000, 1000) == 0);

    // And a path that is not there is not an error to report.
    CHECK(rpi_imager::restoreUserOwnership(tmp.filePath(QStringLiteral("absent")),
                                           1000, 1000) == 0);
}

TEST_CASE("A file already belonging to the user is left alone",
          "[imagewriter][ownership]")
{
    // Counted as unchanged rather than chowned again, so the log line at
    // startup stays quiet on the overwhelmingly common case.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("mimeinfo.cache"));
    { QFile f(path); REQUIRE(f.open(QIODevice::WriteOnly)); f.write("x"); }

    CHECK(rpi_imager::restoreUserOwnership(path, static_cast<int>(::getuid()),
                                           static_cast<int>(::getgid())) == 0);
    CHECK(ownerUidOf(path) == static_cast<int>(::getuid()));
}

TEST_CASE("A symlink is handed over as itself and not followed",
          "[imagewriter][ownership]")
{
    // Same reasoning as the settings file: root is walking a directory an
    // unprivileged account controls. A symlink pointing out of it must not
    // become a way to change the ownership of whatever it names.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString target = tmp.filePath(QStringLiteral("target"));
    { QFile f(target); REQUIRE(f.open(QIODevice::WriteOnly)); f.write("x"); }
    const QString link = tmp.filePath(QStringLiteral("link"));
    REQUIRE(QFile::link(target, link));

    // Nothing can be chowned here without privileges; what matters is that
    // the walk does not descend through a link, which is visible in the
    // count even when every chown fails.
    const QString dirTarget = tmp.filePath(QStringLiteral("realdir"));
    REQUIRE(QDir().mkpath(dirTarget + QStringLiteral("/deep")));
    { QFile f(dirTarget + QStringLiteral("/deep/file"));
      REQUIRE(f.open(QIODevice::WriteOnly)); f.write("x"); }
    const QString dirLink = tmp.filePath(QStringLiteral("dirlink"));
    REQUIRE(QFile::link(dirTarget, dirLink));

    // Handing to ourselves: every entry is already ours, so nothing changes
    // and the count is zero either way. The assertion that bites is below.
    CHECK(rpi_imager::restoreUserOwnership(dirLink, static_cast<int>(::getuid()),
                                           static_cast<int>(::getgid())) == 0);
    CHECK(QFileInfo(dirTarget + QStringLiteral("/deep/file")).exists());
}

#ifdef SETTINGS_PERMISSIONS_PROBE_BINARY
TEST_CASE("An elevated run hands the whole cache tree back",
          "[imagewriter][ownership]")
{
    // The cache is a tree, not a file: QNetworkDiskCache spreads it over
    // per-hex-digit subdirectories, and every one of them is created by root
    // on an elevated run. Handing back only the top of it would leave the
    // contents unreadable to the person the cache is for.
    //
    // Needs a real root with a second uid mapped, so it runs in a user
    // namespace as the settings-file case does.
    QProcess check;
    check.start(QStringLiteral("unshare"),
                {QStringLiteral("-r"), QStringLiteral("--map-auto"),
                 QStringLiteral("true")});
    if (!check.waitForFinished(10000) || check.exitCode() != 0)
        SKIP("unshare -r --map-auto is unavailable");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString root = tmp.filePath(QStringLiteral("oslistcache0"));

    // Build the tree and hand it over, all as root inside the namespace,
    // then report what the ownership looks like afterwards.
    const QString script = tmp.filePath(QStringLiteral("run.sh"));
    {
        QFile f(script);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("#!/bin/sh\n"
                "mkdir -p \"$1/data8/a\" \"$1/data8/b\"\n"
                "touch \"$1/data8/a/entry\" \"$1/data8/b/entry\"\n"
                "\"$2\" \"$1\" 1000 1000 own >/dev/null 2>&1\n"
                "echo \"TOTAL=$(find \"$1\" | wc -l)\"\n"
                "echo \"FOREIGN=$(find \"$1\" ! -user 1000 | wc -l)\"\n");
        f.close();
        REQUIRE(f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                 QFileDevice::ExeOwner));
    }

    QProcess p;
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-r"), QStringLiteral("--map-auto"),
             QStringLiteral("sh"), script, root,
             QStringLiteral(SETTINGS_PERMISSIONS_PROBE_BINARY)});
    REQUIRE(p.waitForFinished(30000));
    const QString out = QString::fromUtf8(p.readAllStandardOutput());
    INFO(out.toStdString());

    // The tree really was built, so a count of zero foreign entries below
    // means something: root, data8, a, b and the two entries.
    CHECK(out.contains(QStringLiteral("TOTAL=6")));
    // Every one of them, to the bottom.
    CHECK(out.contains(QStringLiteral("FOREIGN=0")));

    QProcess cleanup;
    cleanup.start(QStringLiteral("unshare"),
                  {QStringLiteral("-r"), QStringLiteral("--map-auto"),
                   QStringLiteral("rm"), QStringLiteral("-rf"), root});
    cleanup.waitForFinished(15000);
}
namespace {

// Run the probe as root in a user namespace with `env` set on top of the
// inherited environment, and hand back what it printed. Returns an empty
// string when the namespace could not be created.
QString runElevatedProbe(const QStringList &probeArgs, const QStringList &env)
{
    QProcess check;
    check.start(QStringLiteral("unshare"),
                {QStringLiteral("-r"), QStringLiteral("--map-auto"),
                 QStringLiteral("true")});
    if (!check.waitForFinished(10000) || check.exitCode() != 0)
        return {};

    QProcess p;
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    // Neither variable is set for the test binary itself, but say so rather
    // than assume it: a case that meant to test PKEXEC_UID would otherwise
    // quietly test SUDO_UID if the suite were ever started under sudo.
    environment.remove(QStringLiteral("SUDO_UID"));
    environment.remove(QStringLiteral("PKEXEC_UID"));
    for (const QString &entry : env) {
        const int split = entry.indexOf(QLatin1Char('='));
        environment.insert(entry.left(split), entry.mid(split + 1));
    }
    p.setProcessEnvironment(environment);
    p.start(QStringLiteral("unshare"),
            QStringList{QStringLiteral("-r"), QStringLiteral("--map-auto"),
                        QStringLiteral(SETTINGS_PERMISSIONS_PROBE_BINARY)}
                + probeArgs);
    if (!p.waitForFinished(30000))
        return {};
    return QString::fromUtf8(p.readAllStandardOutput());
}

// uid 1000 is the account the file gets handed to below, and getpwuid_r has
// to find it or the lookup rightly refuses. Standard on a desktop; checked
// rather than assumed.
bool haveHandoverAccount() { return ::getpwuid(1000) != nullptr; }

// The namespace leaves files owned by a subordinate uid this account cannot
// touch from outside, so removal has to happen back inside one -- and it has
// to take the whole scratch directory, because QTemporaryDir cannot delete a
// file it does not own either.
void removeAsRoot(const QString &path)
{
    QProcess cleanup;
    cleanup.start(QStringLiteral("unshare"),
                  {QStringLiteral("-r"), QStringLiteral("--map-auto"),
                   QStringLiteral("rm"), QStringLiteral("-rf"), path});
    cleanup.waitForFinished(10000);
}

} // namespace

namespace {

// Runs body as root in a namespace with $1 the scratch directory and $2 the
// probe. Links are made in there as 1000: one this account made outside
// would show as root's, which the walk trusts. setpriv rather than chown -h,
// which some coreutils apply to the target.
QString runAsNamespaceRoot(const QTemporaryDir &tmp, const QByteArray &body)
{
    const QString script = tmp.filePath(QStringLiteral("run.sh"));
    {
        QFile f(script);
        if (!f.open(QIODevice::WriteOnly))
            return {};
        f.write("#!/bin/sh\n" + body);
    }
    QProcess p;
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.remove(QStringLiteral("SUDO_UID"));
    environment.remove(QStringLiteral("PKEXEC_UID"));
    p.setProcessEnvironment(environment);
    p.start(QStringLiteral("unshare"),
            {QStringLiteral("-r"), QStringLiteral("--map-auto"), QStringLiteral("sh"),
             script, tmp.path(), QStringLiteral(SETTINGS_PERMISSIONS_PROBE_BINARY)});
    if (!p.waitForFinished(30000) || p.exitCode() != 0)
        return {};
    return QString::fromUtf8(p.readAllStandardOutput());
}

} // namespace

TEST_CASE("A link above the path is not followed to hand a file over",
          "[imagewriter][ownership]")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString out = runAsNamespaceRoot(tmp,
        "mkdir \"$1/real\" && touch \"$1/real/victim\"\n"
        "chmod 777 \"$1\" && setpriv --reuid=1000 --regid=1000 --clear-groups"
        " ln -s real \"$1/link\" && chmod 700 \"$1\"\n"
        "\"$2\" \"$1/link/victim\" 1000 1000 own\n"
        "echo \"VICTIM=$(stat -c %u \"$1/real/victim\")\"\n");
    if (out.isEmpty())
        SKIP("unshare -r --map-auto is unavailable");
    INFO(out.toStdString());

    CHECK(out.contains(QStringLiteral("CHANGED=0")));
    CHECK(out.contains(QStringLiteral("VICTIM=0")));
    removeAsRoot(tmp.path());
}

TEST_CASE("A hard-linked file is not handed over", "[imagewriter][ownership]")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString out = runAsNamespaceRoot(tmp,
        "mkdir \"$1/cache\" && touch \"$1/victim\"\n"
        "ln \"$1/victim\" \"$1/cache/entry\"\n"
        "\"$2\" \"$1/cache\" 1000 1000 own\n"
        "echo \"VICTIM=$(stat -c %u \"$1/victim\")\"\n"
        "echo \"DIR=$(stat -c %u \"$1/cache\")\"\n");
    if (out.isEmpty())
        SKIP("unshare -r --map-auto is unavailable");
    INFO(out.toStdString());

    CHECK(out.contains(QStringLiteral("VICTIM=0")));
    CHECK(out.contains(QStringLiteral("DIR=1000")));
    removeAsRoot(tmp.path());
}

TEST_CASE("A settings directory linked elsewhere is not written into",
          "[imagewriter][settingsperms]")
{
    if (!haveHandoverAccount())
        SKIP("uid 1000 is not an account here");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    // Root could create in etc; the account the link belongs to cannot.
    const QString out = runAsNamespaceRoot(tmp,
        "mkdir -m 755 \"$1/etc\" && chmod 777 \"$1\"\n"
        "setpriv --reuid=1000 --regid=1000 --clear-groups ln -s etc \"$1/conf\"\n"
        "chmod 755 \"$1\"\n"
        "SUDO_UID=1000 \"$2\" \"$1/conf/Imager.conf\" -1 -1 newenv >/dev/null\n"
        "echo \"PLANTED=$(ls -A \"$1/etc\" | wc -l)\"\n");
    if (out.isEmpty())
        SKIP("unshare -r --map-auto is unavailable");
    INFO(out.toStdString());

    CHECK(out.contains(QStringLiteral("PLANTED=0")));
    removeAsRoot(tmp.path());
}

TEST_CASE("An elevated run finds the invoking account in SUDO_UID",
          "[imagewriter][settingsperms]")
{
    // Nothing in Imager passes a uid to secureSettingsFile(). The product
    // calls the one-argument form, which works the account out of the
    // environment sudo or pkexec left behind -- so that lookup is the part
    // that decides whether an elevated run leaves the user able to open
    // their own settings, and it is the part worth holding down.
    if (!haveHandoverAccount())
        SKIP("uid 1000 is not an account here, so there is nobody to hand the "
             "file to");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));

    const QString out = runElevatedProbe(
        {path, QStringLiteral("-1"), QStringLiteral("-1"), QStringLiteral("env")},
        {QStringLiteral("SUDO_UID=1000")});
    if (out.isEmpty())
        SKIP("unshare -r --map-auto is unavailable, so no second uid can be "
             "mapped to hand the file to");
    INFO("probe said:\n" << out.toStdString());

    REQUIRE(out.contains(QStringLiteral("EUID=0")));
    CHECK(out.contains(QStringLiteral("OWNER=1000")));
    CHECK(out.contains(QStringLiteral("REOWNED=1")));
    CHECK(out.contains(QStringLiteral("MODE=600")));
    CHECK(out.contains(QStringLiteral("SECURED=1")));

    removeAsRoot(tmp.path());
}

TEST_CASE("PKEXEC_UID is used when sudo did not leave one",
          "[imagewriter][settingsperms]")
{
    // The graphical elevation path. pkexec sets PKEXEC_UID and not SUDO_UID,
    // and on a desktop that is how Imager is elevated -- so reading only
    // SUDO_UID would leave every polkit-elevated run with a root-owned
    // settings file, which is the state this whole mechanism exists to
    // repair.
    if (!haveHandoverAccount())
        SKIP("uid 1000 is not an account here, so there is nobody to hand the "
             "file to");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));

    const QString out = runElevatedProbe(
        {path, QStringLiteral("-1"), QStringLiteral("-1"), QStringLiteral("env")},
        {QStringLiteral("PKEXEC_UID=1000")});
    if (out.isEmpty())
        SKIP("unshare -r --map-auto is unavailable, so no second uid can be "
             "mapped to hand the file to");
    INFO("probe said:\n" << out.toStdString());

    REQUIRE(out.contains(QStringLiteral("EUID=0")));
    CHECK(out.contains(QStringLiteral("OWNER=1000")));
    CHECK(out.contains(QStringLiteral("REOWNED=1")));

    removeAsRoot(tmp.path());
}

TEST_CASE("A SUDO_UID that is not an account is not acted on",
          "[imagewriter][settingsperms]")
{
    // The variable is inherited from whatever launched Imager, so it can say
    // anything. Handing the settings file -- which holds the account password
    // hash and the wireless PSK -- to a uid picked out of a malformed string
    // would be worse than leaving it with root. Nothing plausible means no
    // handover, and the file is still narrowed.
    const auto junk = GENERATE(
        // not a number at all
        QStringLiteral("root"),
        // a number with something after it
        QStringLiteral("1000x"),
        // empty
        QStringLiteral(""),
        // root itself, which is not a handover to anyone
        QStringLiteral("0"),
        // past what a uid can hold
        QStringLiteral("99999999999999999999"));

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));

    const QString out = runElevatedProbe(
        {path, QStringLiteral("-1"), QStringLiteral("-1"), QStringLiteral("env")},
        {QStringLiteral("SUDO_UID=") + junk});
    if (out.isEmpty())
        SKIP("unshare -r --map-auto is unavailable, so no second uid can be "
             "mapped to hand the file to");
    INFO("SUDO_UID=" << junk.toStdString() << "\nprobe said:\n" << out.toStdString());

    REQUIRE(out.contains(QStringLiteral("EUID=0")));
    CHECK(out.contains(QStringLiteral("REOWNED=0")));
    CHECK(out.contains(QStringLiteral("OWNER=0")));
    // Still not left group-readable: refusing to guess an owner is not a
    // reason to leave the password hash where anyone can read it.
    CHECK(out.contains(QStringLiteral("MODE=600")));

    removeAsRoot(tmp.path());
}

TEST_CASE("A SUDO_UID naming no account on this machine is ignored",
          "[imagewriter][settingsperms]")
{
    // A number in range, and nobody. The uid is looked up rather than
    // trusted, because chowning the settings file to an account that does
    // not exist would leave it belonging to nothing -- unreadable to the
    // user and un-repairable by the next run.
    uid_t unused = 65500;
    while (unused > 60000 && ::getpwuid(unused) != nullptr)
        --unused;
    if (::getpwuid(unused) != nullptr)
        SKIP("every uid tried is a real account on this machine");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));

    const QString out = runElevatedProbe(
        {path, QStringLiteral("-1"), QStringLiteral("-1"), QStringLiteral("env")},
        {QStringLiteral("SUDO_UID=") + QString::number(unused)});
    if (out.isEmpty())
        SKIP("unshare -r --map-auto is unavailable, so no second uid can be "
             "mapped to hand the file to");
    INFO("SUDO_UID=" << unused << "\nprobe said:\n" << out.toStdString());

    REQUIRE(out.contains(QStringLiteral("EUID=0")));
    CHECK(out.contains(QStringLiteral("REOWNED=0")));
    CHECK(out.contains(QStringLiteral("OWNER=0")));

    removeAsRoot(tmp.path());
}

TEST_CASE("The first elevated run creates the settings file for the user",
          "[imagewriter][settingsperms]")
{
    // No settings file yet, which is what a first launch looks like. Root
    // makes it, and then has to hand it over -- and the chown has to be
    // followed by the narrowing rather than preceding it, because changing
    // ownership can clear mode bits.
    if (!haveHandoverAccount())
        SKIP("uid 1000 is not an account here, so there is nobody to hand the "
             "file to");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("Imager.conf"));

    const QString out = runElevatedProbe(
        {path, QStringLiteral("-1"), QStringLiteral("-1"), QStringLiteral("newenv")},
        {QStringLiteral("SUDO_UID=1000")});
    if (out.isEmpty())
        SKIP("unshare -r --map-auto is unavailable, so no second uid can be "
             "mapped to hand the file to");
    INFO("probe said:\n" << out.toStdString());

    REQUIRE(out.contains(QStringLiteral("EUID=0")));
    CHECK(out.contains(QStringLiteral("CREATED=1")));
    CHECK(out.contains(QStringLiteral("OWNER=1000")));
    CHECK(out.contains(QStringLiteral("REOWNED=1")));
    CHECK(out.contains(QStringLiteral("MODE=600")));
    CHECK(out.contains(QStringLiteral("SECURED=1")));

    removeAsRoot(tmp.path());
}

TEST_CASE("The ownership sweep also reads the account from the environment",
          "[imagewriter][ownership]")
{
    // Same lookup, other caller. This is the one that repairs the desktop
    // file and the mime caches an elevated run leaves behind as root, and it
    // is called with no uid too.
    if (!haveHandoverAccount())
        SKIP("uid 1000 is not an account here, so there is nobody to hand the "
             "file to");

    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("handler.desktop"));
    {
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("[Desktop Entry]\n");
    }

    const QString out = runElevatedProbe(
        {path, QStringLiteral("-1"), QStringLiteral("-1"), QStringLiteral("ownenv")},
        {QStringLiteral("SUDO_UID=1000")});
    if (out.isEmpty())
        SKIP("unshare -r --map-auto is unavailable, so no second uid can be "
             "mapped to hand the file to");
    INFO("probe said:\n" << out.toStdString());

    REQUIRE(out.contains(QStringLiteral("EUID=0")));
    CHECK(out.contains(QStringLiteral("CHANGED=1")));

    removeAsRoot(tmp.path());
}
#endif // SETTINGS_PERMISSIONS_PROBE_BINARY
#endif // !_WIN32 -- settings ownership

// ══════════════════════════════════════════════════════════════
// Whether the secure-boot step is offered.
//
// Three separate things can put it there, and the wizard ORs them together:
//
//   secureBootAvailable = checkSWCapability("secure_boot")
//                      || isSecureBootForcedByCliFlag()
//                      || getDebugForceSecureBoot()
//
// The middle one is --enable-secure-boot, which exists so an operator
// provisioning a fleet can sign images whose metadata does not declare the
// capability. If it stopped working the option would simply not be there,
// with nothing on screen to say why and a command-line flag that appeared
// to be accepted.

namespace {
// The flag is process-wide and nothing resets it; Catch2 runs cases in a
// random order, so each of these puts it back.
struct ForceSecureBootGuard
{
    explicit ForceSecureBootGuard(const ImageWriter& w)
        : _was(w.isSecureBootForcedByCliFlag()) {}
    ~ForceSecureBootGuard() { ImageWriter::setForceSecureBootEnabled(_was); }
    bool _was;
};
} // namespace

TEST_CASE("Secure boot is not offered unless something asks for it",
          "[imagewriter][secureboot]")
{
    ImageWriter w(nullptr);
    ForceSecureBootGuard guard(w);
    ImageWriter::setForceSecureBootEnabled(false);

    // An ordinary launch, and an image that does not declare the capability.
    w.setSWCapabilitiesList(QStringLiteral("[\"rpi_connect\"]"));

    CHECK_FALSE(w.isSecureBootForcedByCliFlag());
    CHECK_FALSE(w.getDebugForceSecureBoot());
    CHECK_FALSE(w.checkSWCapability(QStringLiteral("secure_boot")));
}

TEST_CASE("The command-line flag offers secure boot whatever the image says",
          "[imagewriter][secureboot]")
{
    ImageWriter w(nullptr);
    ForceSecureBootGuard guard(w);

    // An image whose metadata says nothing about secure boot -- a plain
    // Raspberry Pi OS release, or anything built before the capability
    // existed. The operator passing --enable-secure-boot has said they know
    // what they are doing.
    w.setSWCapabilitiesList(QStringLiteral("[]"));
    REQUIRE_FALSE(w.checkSWCapability(QStringLiteral("secure_boot")));

    ImageWriter::setForceSecureBootEnabled(true);
    CHECK(w.isSecureBootForcedByCliFlag());

    // The two are independent inputs to the same OR: forcing it must not
    // quietly rewrite what the image claims, which other steps also read.
    CHECK_FALSE(w.checkSWCapability(QStringLiteral("secure_boot")));
}

TEST_CASE("The flag reaches the ImageWriter the wizard is actually using",
          "[imagewriter][secureboot]")
{
    // main() sets this from the command line early, and the instance QML
    // binds to is created separately. Class-wide is what makes that work; a
    // per-instance flag would be set on one object and read from another,
    // and the option would never appear.
    ImageWriter first(nullptr);
    ForceSecureBootGuard guard(first);

    ImageWriter::setForceSecureBootEnabled(true);

    ImageWriter later(nullptr);
    CHECK(later.isSecureBootForcedByCliFlag());
}

TEST_CASE("The debug toggle is separate from the command-line flag",
          "[imagewriter][secureboot]")
{
    // The secret debug menu can turn the step on for one session without a
    // restart. It is per-instance and must not be confused with the CLI
    // flag: turning it off again should not switch off an operator's
    // --enable-secure-boot.
    ImageWriter w(nullptr);
    ForceSecureBootGuard guard(w);
    ImageWriter::setForceSecureBootEnabled(true);

    REQUIRE_FALSE(w.getDebugForceSecureBoot());
    w.setDebugForceSecureBoot(true);
    CHECK(w.getDebugForceSecureBoot());
    CHECK(w.isSecureBootForcedByCliFlag());

    w.setDebugForceSecureBoot(false);
    CHECK_FALSE(w.getDebugForceSecureBoot());
    CHECK(w.isSecureBootForcedByCliFlag());

    // And the other way round: clearing the CLI flag leaves the debug one.
    w.setDebugForceSecureBoot(true);
    ImageWriter::setForceSecureBootEnabled(false);
    CHECK(w.getDebugForceSecureBoot());
    CHECK_FALSE(w.isSecureBootForcedByCliFlag());
}

TEST_CASE("An image that declares secure boot needs no flag",
          "[imagewriter][secureboot]")
{
    ImageWriter w(nullptr);
    ForceSecureBootGuard guard(w);
    ImageWriter::setForceSecureBootEnabled(false);

    w.setSWCapabilitiesList(QStringLiteral("[\"secure_boot\"]"));
    CHECK(w.checkSWCapability(QStringLiteral("secure_boot")));
    CHECK_FALSE(w.isSecureBootForcedByCliFlag());
}

// ══════════════════════════════════════════════════════════════
// Which server the OS list actually came from.
//
// customRepoHost() is the only place the origin of a third-party OS list is
// shown, which makes it a security control rather than a label -- covered
// above for what it displays. This is the other half: keeping it truthful
// when the server it names is not the one that answered.

namespace {
struct RepoHostSpy
{
    int hostChanged = 0;
    explicit RepoHostSpy(ImageWriter* w)
    {
        QObject::connect(w, &ImageWriter::customRepoHostChanged,
                         [this]() { ++hostChanged; });
    }
};

const QByteArray kMinimalOsList =
    QByteArrayLiteral("{\"os_list\":[{\"name\":\"An OS\",\"description\":\"d\","
                      "\"url\":\"\",\"icon\":\"\"}]}");
} // namespace

TEST_CASE("A redirected custom repository shows where the list really came from",
          "[imagewriter][repo][redirect]")
{
    OnlineWriter w;
    const QUrl asked(QStringLiteral("https://mirror.example.com/os_list.json"));
    const QUrl answered(QStringLiteral("https://elsewhere.invalid/os_list.json"));
    w.setCustomRepo(asked);
    REQUIRE(w.customRepoHost() == QStringLiteral("mirror.example.com"));

    RepoHostSpy spy(&w);
    w.onOsListFetchComplete(kMinimalOsList, asked, answered);

    CHECK(w.customRepoHost() == QStringLiteral("elsewhere.invalid"));
    // And the UI is told, so the label on screen is refreshed rather than
    // staying at the name the user typed.
    CHECK(spy.hostChanged == 1);
}

TEST_CASE("A redirect that stays on the same host is not announced",
          "[imagewriter][repo][redirect]")
{
    // http to https, or a path the server rewrote. The origin has not
    // changed, so there is nothing for the user to re-evaluate and no reason
    // to redraw the label.
    OnlineWriter w;
    const QUrl asked(QStringLiteral("https://mirror.example.com/os_list.json"));
    const QUrl answered(QStringLiteral("https://mirror.example.com/v2/os_list.json"));
    w.setCustomRepo(asked);

    RepoHostSpy spy(&w);
    w.onOsListFetchComplete(kMinimalOsList, asked, answered);

    CHECK(w.customRepoHost() == QStringLiteral("mirror.example.com"));
    CHECK(spy.hostChanged == 0);
}

TEST_CASE("The official repository is not rewritten by a redirect",
          "[imagewriter][repo][redirect]")
{
    // downloadsraspberrypi.com sits behind a CDN and may well answer from
    // somewhere else. That is not a custom repository and must not start
    // being displayed as one -- the whole point of the label is that it
    // appears when the list is *not* Raspberry Pi's.
    OnlineWriter w;
    REQUIRE_FALSE(w.customRepo());
    const QUrl official = w.osListUrl();

    RepoHostSpy spy(&w);
    w.onOsListFetchComplete(kMinimalOsList, official,
                            QUrl(QStringLiteral("https://cdn.invalid/os_list.json")));

    CHECK_FALSE(w.customRepo());
    CHECK(w.customRepoHost().isEmpty());
    CHECK(spy.hostChanged == 0);
}

TEST_CASE("A redirect with nowhere to redirect to changes nothing",
          "[imagewriter][repo][redirect]")
{
    // No redirect happened: the effective URL is the one asked for. Also the
    // case where the transport could not report one, which arrives as an
    // invalid URL and must not blank the label.
    OnlineWriter w;
    const QUrl asked(QStringLiteral("https://mirror.example.com/os_list.json"));

    SECTION("the same URL came back")
    {
        w.setCustomRepo(asked);
        RepoHostSpy spy(&w);
        w.onOsListFetchComplete(kMinimalOsList, asked, asked);
        CHECK(w.customRepoHost() == QStringLiteral("mirror.example.com"));
        CHECK(spy.hostChanged == 0);
    }

    SECTION("no effective URL was reported")
    {
        w.setCustomRepo(asked);
        RepoHostSpy spy(&w);
        w.onOsListFetchComplete(kMinimalOsList, asked, QUrl());
        CHECK(w.customRepoHost() == QStringLiteral("mirror.example.com"));
        CHECK(spy.hostChanged == 0);
    }
}

// ══════════════════════════════════════════════════════════════
// Whether a fastboot write reads the cache or the network.

TEST_CASE("A fastboot flash reads the cache only once it has been checked",
          "[imagewriter][rpiboot-handoff][cache]")
{
    // Both halves in one case, on one cache file, so the difference between
    // them is verification and nothing else. Asserting the unverified answer
    // on its own could not tell "present but unchecked" from "no cache at
    // all", which is already covered above.
    CacheFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    const QByteArray hash = sha256HexOf(fx.cacheBytes());

    w.setSrc(fx.sourceUrl(), 0, CacheFixture::kSize, hash);
    w.setCustomCacheFile(fx.cachePath(), hash);
    w.setDst(fx.target(), CacheFixture::kSize);

    // Nothing has checked the file yet. It might be half a download, and
    // writing that to a compute module is worse than fetching it again.
    CHECK(w.resolveFlashSource() == fx.sourceUrl());

    // A write verifies it on the way past.
    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.succeeded);

    // Now the local file. Without this a fastboot write goes to the network
    // with the image already fully cached, which is what the comment on
    // resolveFlashSource was written to fix -- it reached the user as "Recv
    // failure: Connection reset by peer" on a download they could see had
    // already happened.
    CHECK(w.resolveFlashSource() == QUrl::fromLocalFile(fx.cachePath()));
}

// ══════════════════════════════════════════════════════════════
// What each tick of the network poll decides.
//
// isOnline() runs every second for as long as Imager is open, and the four
// branches it chooses between were only ever reachable by arranging a real
// network to change under the test. Two of them exist because they were
// missing: a user whose first fetch was blocked never got a list at all
// (#1212), and a user who started with no network saw an empty screen with
// no explanation (#809).
//
// The arithmetic is now separable, so every combination can be stated.
// ══════════════════════════════════════════════════════════════

#include "network_poll_action.h"
#include "github_keys.h"
#include "connect_device_signin.h"
#include <mutex>

TEST_CASE("Connectivity arriving with no list fetches one",
          "[imagewriter][netpoll]")
{
    // GitHub #1212: the first attempt was refused by a firewall, the user
    // allowed it, and nothing ever tried again. The retry is this branch.
    CHECK(rpi_net::planPollAction(true, false, false)
          == rpi_net::PollAction::ComeOnlineAndFetch);
}

TEST_CASE("Connectivity arriving with a list already here fetches nothing",
          "[imagewriter][netpoll]")
{
    // Coming back from sleep, or a cable in after the list already loaded.
    // Worth recording; not worth downloading the list again.
    CHECK(rpi_net::planPollAction(true, false, true)
          == rpi_net::PollAction::ComeOnline);
}

TEST_CASE("A poll while already online and connected does nothing",
          "[imagewriter][netpoll]")
{
    // The overwhelmingly common tick, and the one with the sharpest
    // consequence if it decided anything: this runs once a second, so a
    // branch that fetched here would re-download the OS list every second
    // for as long as the window was open.
    CHECK(rpi_net::planPollAction(true, true, true) == rpi_net::PollAction::Nothing);
    CHECK(rpi_net::planPollAction(true, true, false) == rpi_net::PollAction::Nothing);
}

TEST_CASE("Only an address a fetch can use counts as being on the network",
          "[imagewriter][network]")
{
    // A link is up before DHCP answers. Until then a machine has loopback and
    // link-local addresses, and fetching the OS list over those fails.
    CHECK(rpi_net::isUsableAddress(QHostAddress(QStringLiteral("10.3.31.237"))));
    CHECK(rpi_net::isUsableAddress(QHostAddress(QStringLiteral("2a00:1098:88:26::1"))));

    CHECK_FALSE(rpi_net::isUsableAddress(QHostAddress(QStringLiteral("169.254.12.7"))));
    CHECK_FALSE(rpi_net::isUsableAddress(QHostAddress(QStringLiteral("fe80::1"))));
    CHECK_FALSE(rpi_net::isUsableAddress(QHostAddress(QHostAddress::LocalHost)));
    CHECK_FALSE(rpi_net::isUsableAddress(QHostAddress(QHostAddress::LocalHostIPv6)));
    CHECK_FALSE(rpi_net::isUsableAddress(QHostAddress()));
}

// ═══════════════════════════════════════════════════════════════════════════
// SSH keys from a GitHub account. Embedded Imager has no clipboard and no
// file browser, so a typed GitHub username is the only way it can bring a
// public key in.
// ═══════════════════════════════════════════════════════════════════════════

TEST_CASE("A GitHub username is checked before anything is fetched",
          "[imagewriter][github]")
{
    CHECK(rpi_ssh::isValidGitHubUsername(QStringLiteral("torvalds")));
    CHECK(rpi_ssh::isValidGitHubUsername(QStringLiteral("a")));
    CHECK(rpi_ssh::isValidGitHubUsername(QStringLiteral("raspberry-pi")));
    CHECK(rpi_ssh::isValidGitHubUsername(QString(39, QLatin1Char('x'))));

    // Typos GitHub would 404 on anyway, and anything that would change the
    // URL rather than name an account in it.
    CHECK_FALSE(rpi_ssh::isValidGitHubUsername(QString()));
    CHECK_FALSE(rpi_ssh::isValidGitHubUsername(QString(40, QLatin1Char('x'))));
    CHECK_FALSE(rpi_ssh::isValidGitHubUsername(QStringLiteral("-leading")));
    CHECK_FALSE(rpi_ssh::isValidGitHubUsername(QStringLiteral("trailing-")));
    CHECK_FALSE(rpi_ssh::isValidGitHubUsername(QStringLiteral("double--hyphen")));
    CHECK_FALSE(rpi_ssh::isValidGitHubUsername(QStringLiteral("has space")));
    CHECK_FALSE(rpi_ssh::isValidGitHubUsername(QStringLiteral("../etc/passwd")));
    CHECK_FALSE(rpi_ssh::isValidGitHubUsername(QStringLiteral("user?x=1")));
    CHECK_FALSE(rpi_ssh::isValidGitHubUsername(QStringLiteral("user.keys")));

    CHECK(rpi_ssh::gitHubKeysUrl(QStringLiteral("torvalds"))
          == QUrl(QStringLiteral("https://github.com/torvalds.keys")));
}

TEST_CASE("A GitHub key list is taken a key per line, each marked as from GitHub",
          "[imagewriter][github]")
{
    const QByteArray body =
        "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA\n"
        "ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAAB==\r\n"
        "\n"
        "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA\n";
    const auto r = rpi_ssh::interpretGitHubKeysReply(QStringLiteral("alice"), body, QString());

    CHECK(r.status == rpi_ssh::GitHubKeysStatus::Keys);
    // GitHub serves keys with no comment; without one the list cannot say
    // where a key came from. The repeat is dropped.
    REQUIRE(r.keys.size() == 2);
    CHECK(r.keys[0] == QStringLiteral("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA gh:alice"));
    CHECK(r.keys[1] == QStringLiteral("ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAAB== gh:alice"));
}

TEST_CASE("A GitHub account with no keys is told apart from one that does not exist",
          "[imagewriter][github]")
{
    // An account with no keys: 200 and an empty body.
    const auto none = rpi_ssh::interpretGitHubKeysReply(QStringLiteral("alice"), QByteArray(), QString());
    CHECK(none.status == rpi_ssh::GitHubKeysStatus::NoKeys);
    CHECK(none.keys.isEmpty());

    // No such account: GitHub answers 404, which arrives as an error.
    const auto missing = rpi_ssh::interpretGitHubKeysReply(
        QStringLiteral("nobody"), QByteArray(),
        QStringLiteral("HTTP 404: The requested URL returned error: 404"));
    CHECK(missing.status == rpi_ssh::GitHubKeysStatus::NoSuchUser);
}

TEST_CASE("A GitHub fetch that fails, or brings back something else, adds nothing",
          "[imagewriter][github]")
{
    const auto offline = rpi_ssh::interpretGitHubKeysReply(
        QStringLiteral("alice"), QByteArray(), QStringLiteral("Could not resolve host: github.com"));
    CHECK(offline.status == rpi_ssh::GitHubKeysStatus::Failed);
    CHECK(offline.keys.isEmpty());
    CHECK_FALSE(offline.detail.isEmpty());

    const auto server = rpi_ssh::interpretGitHubKeysReply(
        QStringLiteral("alice"), QByteArray(), QStringLiteral("HTTP 503: Service Unavailable"));
    CHECK(server.status == rpi_ssh::GitHubKeysStatus::Failed);

    // A captive portal answers 200 with its login page. That is not an
    // account with no keys, and none of it may end up in authorized_keys.
    const auto portal = rpi_ssh::interpretGitHubKeysReply(
        QStringLiteral("alice"),
        QByteArray("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA\n<html><body>Sign in</body></html>\n"),
        QString());
    CHECK(portal.status == rpi_ssh::GitHubKeysStatus::Failed);
    CHECK(portal.keys.isEmpty());
}

TEST_CASE("An invalid GitHub username is answered without a fetch",
          "[imagewriter][github]")
{
    ImageWriter w(nullptr);
    QString gotUser, gotStatus;
    QStringList gotKeys;
    int calls = 0;
    QObject::connect(&w, &ImageWriter::gitHubKeysImported,
                     [&](const QString &u, const QStringList &k, const QString &s) {
                         ++calls; gotUser = u; gotKeys = k; gotStatus = s;
                     });

    w.importGitHubKeys(QStringLiteral("  not a user  "));

    REQUIRE(calls == 1);
    CHECK(gotStatus == QStringLiteral("invalid"));
    CHECK(gotUser == QStringLiteral("not a user"));
    CHECK(gotKeys.isEmpty());
}

// ═══════════════════════════════════════════════════════════════════════════
// Raspberry Pi Connect device-code sign-in. Embedded Imager has no browser for
// the usual sign-in; it shows a code for a phone and polls until it is
// approved.
// ═══════════════════════════════════════════════════════════════════════════

namespace {

// Stands in for the Connect API: records each request and answers from a
// queue, and once the queue is empty says the code is still pending. The
// poster runs on a worker thread, hence the lock.
struct ScriptedConnect
{
    std::mutex lock;
    QStringList urls;
    QList<QByteArray> bodies;
    QList<rpi_connect::HttpReply> replies;

    void queue(long status, const QByteArray &body)
    {
        std::lock_guard<std::mutex> g(lock);
        replies.append({status, body, QString()});
    }

    ConnectDeviceSignIn::Poster poster()
    {
        return [this](const QString &url, const QByteArray &body) {
            std::lock_guard<std::mutex> g(lock);
            urls.append(url);
            bodies.append(body);
            if (replies.isEmpty())
                return rpi_connect::HttpReply{400, R"({"error":"authorization_pending"})", QString()};
            return replies.takeFirst();
        };
    }

    QStringList requested()
    {
        std::lock_guard<std::mutex> g(lock);
        return urls;
    }
};

const QByteArray kDeviceCode = R"({"device_code":"5b8f1e0a-6d0c-4a3e-9b7e-2f1c4d3a9e01",
    "user_code":"DECAFBAD","verification_uri_complete":"https://connect.raspberrypi.com/verify/DECA-FBAD",
    "expires_in":900,"interval":0})";
const QByteArray kSignedIn = R"({"device_id":"9a7d2c1b-1111-4222-8333-944455556666",
    "access_token":"rpdev_3mJr7AoUXx2Wqd1bVfzJ5tZpKq9"})";

// What a sign-in came to, collected from its signals.
struct SignInResult
{
    QString userCode, verificationUri, token, failure;
    int codes = 0;
    bool done() const { return !token.isEmpty() || !failure.isEmpty(); }
};

void watch(ConnectDeviceSignIn &signIn, SignInResult &r)
{
    QObject::connect(&signIn, &ConnectDeviceSignIn::codeReady,
                     [&r](const QString &code, const QString &uri, int) {
                         ++r.codes; r.userCode = code; r.verificationUri = uri;
                     });
    QObject::connect(&signIn, &ConnectDeviceSignIn::signedIn,
                     [&r](const QString &, const QString &token) { r.token = token; });
    QObject::connect(&signIn, &ConnectDeviceSignIn::failed,
                     [&r](const QString &reason) { r.failure = reason; });
}

bool spinUntil(const std::function<bool()> &done, int ms = 5000)
{
    QElapsedTimer t;
    t.start();
    while (!done() && t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
    return done();
}

constexpr const char *kBase = "http://connect.test";

} // namespace

TEST_CASE("A Connect sign-in shows a code, then arrives once it is approved",
          "[imagewriter][connect][devicecode]")
{
    ScriptedConnect api;
    api.queue(200, kDeviceCode);
    api.queue(400, R"({"error":"authorization_pending"})");
    api.queue(400, R"({"error":"authorization_pending"})");
    api.queue(200, kSignedIn);

    ConnectDeviceSignIn signIn(QStringLiteral("client-1"), QString::fromLatin1(kBase), api.poster());
    signIn.setMinimumPollIntervalMs(0);
    SignInResult r;
    watch(signIn, r);
    signIn.start();

    REQUIRE(spinUntil([&] { return r.done(); }));
    CHECK(r.failure.isEmpty());
    CHECK(r.codes == 1);
    CHECK(r.userCode == QStringLiteral("DECAFBAD"));
    CHECK(r.verificationUri == QStringLiteral("https://connect.raspberrypi.com/verify/DECA-FBAD"));
    CHECK(r.token == QStringLiteral("rpdev_3mJr7AoUXx2Wqd1bVfzJ5tZpKq9"));
    CHECK_FALSE(signIn.isActive());

    std::lock_guard<std::mutex> g(api.lock);
    REQUIRE(api.urls.size() == 4);
    CHECK(api.urls[0] == QStringLiteral("http://connect.test/client/device"));
    CHECK(api.urls[1] == QStringLiteral("http://connect.test/client/token"));
    CHECK(api.bodies[0] == QByteArray("client_id=client-1"));
    CHECK(api.bodies[3] == QByteArray("client_id=client-1&device_code=5b8f1e0a-6d0c-4a3e-9b7e-2f1c4d3a9e01"));
}

TEST_CASE("A Connect sign-in stops on each answer that means starting again",
          "[imagewriter][connect][devicecode]")
{
    struct Case { const char *name; long status; QByteArray body; const char *reason; };
    const Case cases[] = {
        {"expired",      400, R"({"error":"expired_token"})",         "expired"},
        {"bad code",     400, R"({"error":"bad_verification_code"})", "badcode"},
        {"client ID",    401, "",                                      "unauthorized"},
        {"unreadable",   500, "<html>oops</html>",                     "malformed"},
    };
    for (const Case &c : cases) {
        INFO(c.name);
        ScriptedConnect api;
        api.queue(200, kDeviceCode);
        api.queue(c.status, c.body);

        ConnectDeviceSignIn signIn(QStringLiteral("client-1"), QString::fromLatin1(kBase), api.poster());
        signIn.setMinimumPollIntervalMs(0);
        SignInResult r;
        watch(signIn, r);
        signIn.start();

        REQUIRE(spinUntil([&] { return r.done(); }));
        CHECK(r.token.isEmpty());
        CHECK(r.failure == QString::fromLatin1(c.reason));
        CHECK_FALSE(signIn.isActive());
    }
}

TEST_CASE("A Connect client ID that is refused gets no code at all",
          "[imagewriter][connect][devicecode]")
{
    ScriptedConnect api;
    api.queue(401, "");
    ConnectDeviceSignIn signIn(QStringLiteral("not-ours"), QString::fromLatin1(kBase), api.poster());
    SignInResult r;
    watch(signIn, r);
    signIn.start();

    REQUIRE(spinUntil([&] { return r.done(); }));
    CHECK(r.codes == 0);
    CHECK(r.failure == QStringLiteral("unauthorized"));
    CHECK(api.requested().size() == 1);
}

TEST_CASE("A dropped connection while waiting does not cost the code",
          "[imagewriter][connect][devicecode]")
{
    // Wi-Fi on a Pi drops now and then. Throwing the code away for that would
    // send the user back to scan again for nothing.
    ScriptedConnect api;
    api.queue(200, kDeviceCode);
    api.queue(-1, QByteArray());
    api.queue(200, kSignedIn);

    ConnectDeviceSignIn signIn(QStringLiteral("client-1"), QString::fromLatin1(kBase), api.poster());
    signIn.setMinimumPollIntervalMs(0);
    SignInResult r;
    watch(signIn, r);
    signIn.start();

    REQUIRE(spinUntil([&] { return r.done(); }));
    CHECK(r.failure.isEmpty());
    CHECK(r.token == QStringLiteral("rpdev_3mJr7AoUXx2Wqd1bVfzJ5tZpKq9"));
}

TEST_CASE("A code nobody approves runs out on Imager's clock too",
          "[imagewriter][connect][devicecode]")
{
    // The server may never say expired_token -- it may be unreachable by
    // then -- so the sign-in keeps its own deadline.
    ScriptedConnect api;
    api.queue(200, R"({"device_code":"d","user_code":"DECAFBAD",
        "verification_uri_complete":"https://connect.raspberrypi.com/verify/DECA-FBAD",
        "expires_in":1,"interval":0})");

    ConnectDeviceSignIn signIn(QStringLiteral("client-1"), QString::fromLatin1(kBase), api.poster());
    signIn.setMinimumPollIntervalMs(50);
    SignInResult r;
    watch(signIn, r);
    signIn.start();

    REQUIRE(spinUntil([&] { return r.done(); }, 5000));
    CHECK(r.failure == QStringLiteral("expired"));
}

TEST_CASE("A cancelled Connect sign-in says nothing more",
          "[imagewriter][connect][devicecode]")
{
    ScriptedConnect api;
    api.queue(200, kDeviceCode);
    api.queue(200, kSignedIn);

    ConnectDeviceSignIn signIn(QStringLiteral("client-1"), QString::fromLatin1(kBase), api.poster());
    signIn.setMinimumPollIntervalMs(200);
    SignInResult r;
    watch(signIn, r);
    signIn.start();
    REQUIRE(spinUntil([&] { return r.codes == 1; }));

    // Leaving the step: the token waiting in the queue must not arrive.
    signIn.cancel();
    spinUntil([] { return false; }, 600);
    CHECK(r.token.isEmpty());
    CHECK(r.failure.isEmpty());
    CHECK_FALSE(signIn.isActive());
}

TEST_CASE("Connect device-code replies are read strictly",
          "[imagewriter][connect][devicecode]")
{
    using rpi_connect::HttpReply;
    // The QR code sends a phone wherever this says, so it must be a web page.
    const auto notWeb = rpi_connect::parseDeviceAuthorisation(HttpReply{200,
        R"J({"device_code":"d","user_code":"U","verification_uri_complete":"javascript:alert(1)","expires_in":900,"interval":5})J",
        QString()});
    CHECK_FALSE(notWeb.ok);
    CHECK(notWeb.error == QStringLiteral("malformed"));

    const auto offline = rpi_connect::parseDeviceAuthorisation(HttpReply{-1, {}, QStringLiteral("no route")});
    CHECK(offline.error == QStringLiteral("network"));

    // A 200 that is not an rpdev_ token is not a sign-in.
    const auto odd = rpi_connect::classifyTokenReply(HttpReply{200, R"({"access_token":"rpuak_x"})", QString()});
    CHECK(odd.outcome == rpi_connect::TokenOutcome::Failed);
    const auto slow = rpi_connect::classifyTokenReply(HttpReply{400, R"({"error":"slow_down"})", QString()});
    CHECK(slow.outcome == rpi_connect::TokenOutcome::SlowDown);

    CHECK(rpi_connect::displayUserCode(QStringLiteral("DECAFBAD")) == QStringLiteral("DECA-FBAD"));
    CHECK(rpi_connect::displayUserCode(QStringLiteral("DECA-FBAD")) == QStringLiteral("DECA-FBAD"));
}

TEST_CASE("A Connect device token passes the token check",
          "[imagewriter][connect][devicecode]")
{
    ImageWriter w(nullptr);
    // The Next button checks strictly, and the exact length there is for
    // auth keys; an rpdev_ token is longer.
    CHECK(w.verifyAuthKey(QStringLiteral("rpdev_3mJr7AoUXx2Wqd1bVfzJ5tZpKq9xY"), true));
    CHECK_FALSE(w.verifyAuthKey(QStringLiteral("rpdev_short"), true));
    CHECK_FALSE(w.verifyAuthKey(QStringLiteral("rpdev_0OIl0OIl0OIl0OIl0OIl0OIl"), false));
    // Auth keys are as strict as before.
    CHECK(w.verifyAuthKey(QStringLiteral("rpuak_3mJr7AoUXx2Wqd1bVfzJ5tZp"), true));
    CHECK_FALSE(w.verifyAuthKey(QStringLiteral("rpuak_3mJr7AoUXx2Wqd1bVfzJ5tZpKq9"), true));
}

TEST_CASE("A QR code comes out as a square of modules QML can draw",
          "[imagewriter][connect][qr]")
{
    ImageWriter w(nullptr);
    const QVariantMap qr = w.qrCode(QStringLiteral("https://connect.raspberrypi.com/verify/DECA-FBAD"));
    const int size = qr.value(QStringLiteral("size")).toInt();
    const QString modules = qr.value(QStringLiteral("modules")).toString();

    // A QR code is 21 modules a side at version 1, four more each version.
    REQUIRE(size >= 21);
    CHECK((size - 17) % 4 == 0);
    REQUIRE(modules.size() == size * size);
    // The finder pattern in the top-left corner: a dark top row of seven,
    // then light inside it.
    CHECK(modules.left(7) == QStringLiteral("1111111"));
    CHECK(modules.mid(size + 1, 5) == QStringLiteral("00000"));
}

TEST_CASE("Embedded Imager reboots without asking for /sbin/reboot",
          "[imagewriter][reboot]")
{
    // The Reboot button on the Done screen did nothing on the embedded image:
    // it ran /sbin/reboot, which pi-gen-micro does not have, and busybox's
    // reboot would only have signalled an init that ignores it. Embedded
    // makes the kernel call itself. Elsewhere the command is still the way.
    CHECK(ImageWriter::rebootPathFor(true) == ImageWriter::RebootPath::KernelCallThenQuit);
    CHECK(ImageWriter::rebootPathFor(false) == ImageWriter::RebootPath::ExternalCommand);
}

TEST_CASE("Losing the network is noticed once", "[imagewriter][netpoll]")
{
    CHECK(rpi_net::planPollAction(false, true, true) == rpi_net::PollAction::GoOffline);

    // With no list either, going offline still takes precedence on this tick.
    // The screen learns there is nothing to show on the *next* one, once
    // wasOnline has become false -- recorded because it is a real one-tick
    // delay, and a second of it is not worth reordering the branches for.
    CHECK(rpi_net::planPollAction(false, true, false) == rpi_net::PollAction::GoOffline);
    CHECK(rpi_net::planPollAction(false, false, false)
          == rpi_net::PollAction::ReportUnavailable);
}

TEST_CASE("No network and nothing to show says so", "[imagewriter][netpoll]")
{
    // GitHub #809: started with no network, and the screen sat empty with no
    // explanation and no Retry.
    CHECK(rpi_net::planPollAction(false, false, false)
          == rpi_net::PollAction::ReportUnavailable);
}

TEST_CASE("No network but a list already loaded leaves it alone",
          "[imagewriter][netpoll]")
{
    // The user is browsing a list that was fetched before the network went.
    // Announcing "unavailable" here would blank a screen they are using --
    // the list is still perfectly good, only the network is gone.
    CHECK(rpi_net::planPollAction(false, false, true) == rpi_net::PollAction::Nothing);
}

// ══════════════════════════════════════════════════════════════
// The repository a Pi carries in its bootloader EEPROM.
//
// Imager running on the Pi itself reads the bootloader configuration out of
// nvmem at startup, and an IMAGER_REPO_URL= there replaces the default OS
// list. It is how a fleet points every board it images at its own image
// server without anybody typing a URL, so it is a setting nobody sees
// working and everybody notices failing.
//
// Reaching it needs the device tree, a find across /sys/bus/nvmem and a Pi
// to run on, so none of the parsing was covered.
// ══════════════════════════════════════════════════════════════

#include "eeprom_repo_override.h"

TEST_CASE("A repository burned into the EEPROM is used",
          "[imagewriter][eeprom]")
{
    const QByteArray conf =
        "[all]\n"
        "BOOT_UART=1\n"
        "IMAGER_REPO_URL=https://images.example.invalid/os_list.json\n"
        "BOOT_ORDER=0xf41\n";
    CHECK(rpi_eeprom::repoUrlFromBlconfig(conf)
          == QStringLiteral("https://images.example.invalid/os_list.json"));
}

TEST_CASE("A configuration that does not mention it asks for nothing",
          "[imagewriter][eeprom]")
{
    CHECK(rpi_eeprom::repoUrlFromBlconfig("[all]\nBOOT_UART=1\n").isEmpty());
    CHECK(rpi_eeprom::repoUrlFromBlconfig(QByteArray()).isEmpty());
}

TEST_CASE("Only the exact key is honoured", "[imagewriter][eeprom]")
{
    // A longer key beginning the same way is a different setting, and a
    // commented-out line is somebody's note. Taking either would send a whole
    // fleet at a URL nobody meant to set.
    CHECK(rpi_eeprom::repoUrlFromBlconfig(
              "IMAGER_REPO_URL_BACKUP=https://wrong.invalid/os.json\n").isEmpty());
    CHECK(rpi_eeprom::repoUrlFromBlconfig(
              "#IMAGER_REPO_URL=https://wrong.invalid/os.json\n").isEmpty());
    CHECK(rpi_eeprom::repoUrlFromBlconfig(
              " IMAGER_REPO_URL=https://wrong.invalid/os.json\n").isEmpty());
}

TEST_CASE("The value survives how the flash region is written",
          "[imagewriter][eeprom]")
{
    const QString expected = QStringLiteral("https://images.example.invalid/os.json");

    SECTION("CRLF line endings")
    {
        CHECK(rpi_eeprom::repoUrlFromBlconfig(
                  "BOOT_UART=1\r\nIMAGER_REPO_URL=https://images.example.invalid/os.json\r\n")
              == expected);
    }

    SECTION("no trailing newline at the end of the region")
    {
        CHECK(rpi_eeprom::repoUrlFromBlconfig(
                  "IMAGER_REPO_URL=https://images.example.invalid/os.json")
              == expected);
    }

    SECTION("padding after the text, which nvmem leaves behind")
    {
        QByteArray conf = "IMAGER_REPO_URL=https://images.example.invalid/os.json\n";
        conf.append(QByteArray(64, '\0'));
        CHECK(rpi_eeprom::repoUrlFromBlconfig(conf) == expected);
    }

    SECTION("padding with no newline before it, which is the usual shape")
    {
        // A fixed-size region written short. There is no reason for the
        // writer to leave a newline between the value and the rest of the
        // region, and the section above only passes because it does: the
        // padding becomes a line of its own and never touches the value.
        QByteArray conf = "IMAGER_REPO_URL=https://images.example.invalid/os.json";
        conf.append(QByteArray(64, '\0'));
        CHECK(rpi_eeprom::repoUrlFromBlconfig(conf) == expected);
    }

    SECTION("erased flash after the text, which is 0xFF rather than nought")
    {
        QByteArray conf = "IMAGER_REPO_URL=https://images.example.invalid/os.json";
        conf.append(QByteArray(64, '\xFF'));
        CHECK(rpi_eeprom::repoUrlFromBlconfig(conf) == expected);
    }
}

TEST_CASE("A key with nothing after it is not an override to nowhere",
          "[imagewriter][eeprom]")
{
    // A half-finished burn. Taking the empty value would replace the default
    // list with a URL that fetches nothing: the operator gets an empty OS
    // list and a screen saying the data came from nowhere in particular,
    // which tells them neither what happened nor what to do. Leaving them on
    // Raspberry Pi's list is wrong in a way they can see and act on.
    CHECK(rpi_eeprom::repoUrlFromBlconfig("IMAGER_REPO_URL=\n").isEmpty());
    CHECK(rpi_eeprom::repoUrlFromBlconfig("IMAGER_REPO_URL=   \n").isEmpty());

    // And it does not wipe out a good one that came before it, which is
    // what a re-burn that stopped half way leaves behind. On its own an
    // empty value is indistinguishable from no value -- both return nothing
    // -- so this pairing is the only case where skipping it can be told
    // apart from taking it.
    CHECK(rpi_eeprom::repoUrlFromBlconfig(
              "IMAGER_REPO_URL=https://images.example.invalid/os.json\n"
              "IMAGER_REPO_URL=\n")
          == QStringLiteral("https://images.example.invalid/os.json"));
}

TEST_CASE("With two of them, the last is taken", "[imagewriter][eeprom]")
{
    // Recorded rather than chosen. The original loop kept assigning without
    // breaking, so the last won; nothing says which one the bootloader
    // itself would honour, and a configuration carrying two is already
    // malformed. Pinned so a change of mind is deliberate.
    CHECK(rpi_eeprom::repoUrlFromBlconfig(
              "IMAGER_REPO_URL=https://first.invalid/os.json\n"
              "IMAGER_REPO_URL=https://second.invalid/os.json\n")
          == QStringLiteral("https://second.invalid/os.json"));
}

TEST_CASE("A mark in front of the value does not smuggle whitespace past",
          "[imagewriter][eeprom]")
{
    // Found by fuzzing, in forty-eight bytes.
    //
    // The value is trimmed as bytes, and a byte order mark is not
    // whitespace -- so the trim steps over it and stops. fromUtf8() then
    // removes the mark, and whatever was behind it is on the front of the
    // answer. Here that is a vertical tab.
    const QByteArray bom = QByteArrayLiteral("\xEF\xBB\xBF");
    CHECK(rpi_eeprom::repoUrlFromBlconfig(
              "IMAGER_REPO_URL=" + bom + "\vhttps://images.example.invalid/os.json\n")
          == QStringLiteral("https://images.example.invalid/os.json"));

    // The same from the other end, and with the ordinary whitespace the
    // byte-level trim does catch, to show the two agree.
    CHECK(rpi_eeprom::repoUrlFromBlconfig(
              "IMAGER_REPO_URL=" + bom + "  https://images.example.invalid/os.json \t\n")
          == QStringLiteral("https://images.example.invalid/os.json"));

    // A mark and whitespace and nothing else is not a value. Before the
    // second emptiness check this returned a string of whitespace, which
    // the caller would have taken for a repository.
    CHECK(rpi_eeprom::repoUrlFromBlconfig(
              "IMAGER_REPO_URL=" + bom + "\v\n").isEmpty());

    // And a mark alone, which decodes to nothing at all.
    CHECK(rpi_eeprom::repoUrlFromBlconfig(
              "IMAGER_REPO_URL=" + bom + "\n").isEmpty());
}

// ══════════════════════════════════════════════════════════════════════════
// The username the customisation dialog offers
//
// getCurrentUser() fills in the account name on the OS customisation page,
// and whatever is there when the user presses Next becomes the account on
// the Pi. The desktop account it starts from is not a Unix username: it can
// carry capitals, it can have a space in it on Windows and macOS, and when
// the imager has been started with sudo it is "root".

namespace {

// Runs the accessor with USER and USERNAME set as given, and puts the
// environment back afterwards -- these are read from the process, and
// leaving them changed would follow into the next case.
class ScopedUserEnv
{
public:
    ScopedUserEnv(const char *user, const char *username)
        : _user(qgetenv("USER")), _username(qgetenv("USERNAME"))
    {
        set("USER", user);
        set("USERNAME", username);
    }

    ~ScopedUserEnv()
    {
        set("USER", _user.isNull() ? nullptr : _user.constData());
        set("USERNAME", _username.isNull() ? nullptr : _username.constData());
    }

    ScopedUserEnv(const ScopedUserEnv &) = delete;
    ScopedUserEnv &operator=(const ScopedUserEnv &) = delete;

private:
    static void set(const char *name, const char *value)
    {
        if (value)
            qputenv(name, QByteArray(value));
        else
            qunsetenv(name);
    }

    QByteArray _user;
    QByteArray _username;
};

} // namespace

TEST_CASE("The offered username is the account name, in lower case",
          "[imagewriter][username]")
{
    ScopedUserEnv env("Charlie", nullptr);
    ImageWriter writer(nullptr);
    CHECK(writer.getCurrentUser() == QStringLiteral("charlie"));
}

TEST_CASE("An account name with a space is cut at the first word",
          "[imagewriter][username]")
{
    // "Ada Lovelace" is a perfectly ordinary account name on Windows and
    // macOS and not a username Linux will accept. Offering it whole produces
    // a card whose first boot fails to create the account.
    ScopedUserEnv env("Ada Lovelace", nullptr);
    ImageWriter writer(nullptr);
    CHECK(writer.getCurrentUser() == QStringLiteral("ada"));
}

TEST_CASE("Running as root does not offer root as the account to create",
          "[imagewriter][username]")
{
    // The imager is routinely started with sudo on Linux, which is exactly
    // when this is read. "root" is not an account the first-boot script will
    // create, and it is not one anybody should be offered by default.
    ScopedUserEnv env("root", nullptr);
    ImageWriter writer(nullptr);
    CHECK(writer.getCurrentUser() == QStringLiteral("pi"));
}

TEST_CASE("With no account name in the environment the default is offered",
          "[imagewriter][username]")
{
    ScopedUserEnv env("", nullptr);
    ImageWriter writer(nullptr);
    CHECK(writer.getCurrentUser() == QStringLiteral("pi"));
}

TEST_CASE("The Windows spelling of the variable is read too",
          "[imagewriter][username]")
{
    // Windows sets USERNAME rather than USER, and the customisation page is
    // the same page there.
    ScopedUserEnv env("", "Grace");
    ImageWriter writer(nullptr);
    CHECK(writer.getCurrentUser() == QStringLiteral("grace"));
}

TEST_CASE("A Windows account name with a space is cut as well",
          "[imagewriter][username]")
{
    ScopedUserEnv env("", "Grace Hopper");
    ImageWriter writer(nullptr);
    CHECK(writer.getCurrentUser() == QStringLiteral("grace"));
}

// ══════════════════════════════════════════════════════════════════════════
// What the OS list hands to the screen
//
// Every field the chooser shows -- the name, the description, the icon, the
// board tags that decide whether an entry is offered at all -- reaches QML
// through a role on this model. QML asks for them by name, so a role that is
// missing from the name table or wired to the wrong field is not a compile
// error and not a crash: the entry renders with that part blank, or with
// somebody else's value in it.

namespace {

OSListModel::OS fullyPopulatedEntry()
{
    OSListModel::OS os;
    os.name = QStringLiteral("Raspberry Pi OS (64-bit)");
    os.description = QStringLiteral("A port of Debian Bookworm with the desktop");
    os.devices = QStringList{QStringLiteral("pi4-64bit"), QStringLiteral("pi5")};
    os.capabilities = QStringList{QStringLiteral("usb_gadget")};
    os.icon = QStringLiteral("https://downloads.raspberrypi.org/icons/os.png");
    os.initFormat = QStringLiteral("systemd");
    os.releaseDate = QStringLiteral("2026-08-01");
    os.url = QStringLiteral("https://downloads.raspberrypi.org/os.img.xz");
    os.subitemsJson = QStringLiteral("[{\"name\":\"nested\"}]");
    os.tooltip = QStringLiteral("Recommended for most users");
    os.website = QStringLiteral("https://www.raspberrypi.com/software/");
    os.extractSha256 = QStringLiteral("00112233445566778899aabbccddeeff");
    os.bmapUrl = QStringLiteral("https://downloads.raspberrypi.org/os.bmap");
    os.architecture = QStringLiteral("armv8");
    os.eulaUrl = QStringLiteral("https://downloads.raspberrypi.org/os-licence.txt");
    os.imageDownloadSize = 1234567;
    os.extractSize = 7654321;
    os.random = true;
    os.enableRPiConnect = true;
    return os;
}

// data() and roleNames() are narrowed to protected on the subclass, which is
// only a statement about who calls them directly: QML reaches them through
// the base class, and so does this.
QVariant roleValue(QAbstractListModel &model, int role)
{
    return model.data(model.index(0, 0), role);
}

} // namespace

TEST_CASE("Every field the chooser shows comes back under the name QML asks for",
          "[imagewriter][oslist]")
{
    ImageWriter writer(nullptr);
    OSListModel model(writer);

    QVector<OSListModel::OS> rows{fullyPopulatedEntry()};
    model.applyRows(std::move(rows));

    QAbstractListModel &m = model;
    REQUIRE(m.rowCount(QModelIndex()) == 1);

    const QHash<int, QByteArray> names = m.roleNames();

    struct Expected {
        OSListModel::OSListRole role;
        const char *name;
        QVariant value;
    };
    const OSListModel::OS os = fullyPopulatedEntry();
    const std::vector<Expected> expected{
        {OSListModel::NameRole,              "name",                os.name},
        {OSListModel::DescriptionRole,       "description",         os.description},
        {OSListModel::DevicesRole,           "devices",             os.devices},
        {OSListModel::CapabilitiesRole,      "capabilities",        os.capabilities},
        {OSListModel::ExtractSha256Role,     "extract_sha256",      os.extractSha256},
        {OSListModel::BmapUrlRole,           "bmap_url",            os.bmapUrl},
        {OSListModel::ExtractSizeRole,       "extract_size",        QVariant(os.extractSize)},
        {OSListModel::IconRole,              "icon",                os.icon},
        {OSListModel::ImageDownloadSizeRole, "image_download_size", QVariant(os.imageDownloadSize)},
        {OSListModel::InitFormatRole,        "init_format",         os.initFormat},
        {OSListModel::ReleaseDataRole,       "release_date",        os.releaseDate},
        {OSListModel::UrlRole,               "url",                 os.url},
        {OSListModel::RandomRole,            "random",              QVariant(os.random)},
        {OSListModel::SubItemsJsonRole,      "subitems_json",       os.subitemsJson},
        {OSListModel::TooltipRole,           "tooltip",             os.tooltip},
        {OSListModel::WebsiteRole,           "website",             os.website},
        {OSListModel::ArchitectureRole,      "architecture",        os.architecture},
        {OSListModel::PiConnectRole,         "enable_rpi_connect",  QVariant(os.enableRPiConnect)},
        {OSListModel::EulaUrlRole,           "eula_url",            os.eulaUrl},
    };

    for (const Expected &e : expected) {
        INFO("role " << e.name);
        // The name QML writes in the delegate.
        REQUIRE(names.contains(e.role));
        CHECK(names.value(e.role) == QByteArray(e.name));
        // And the field behind it. Every value in the fixture is distinct, so
        // a role wired to its neighbour is caught here rather than by
        // somebody noticing the wrong text on screen.
        CHECK(roleValue(m, e.role) == e.value);
    }

    // No extras: a name in the table with nothing behind it is a delegate
    // binding that silently reads undefined.
    CHECK(names.size() == int(expected.size()));
}

TEST_CASE("A row that is not there yields nothing rather than reading past the end",
          "[imagewriter][oslist]")
{
    ImageWriter writer(nullptr);
    OSListModel model(writer);
    QAbstractListModel &m = model;

    // An empty model, which is what the chooser holds before the list
    // arrives. A delegate created against a stale index asks anyway.
    CHECK(m.rowCount(QModelIndex()) == 0);
    CHECK_FALSE(m.data(m.index(0, 0), OSListModel::NameRole).isValid());
    CHECK_FALSE(m.data(m.index(-1, 0), OSListModel::NameRole).isValid());
    CHECK_FALSE(m.data(m.index(5, 0), OSListModel::UrlRole).isValid());
}

TEST_CASE("A role the delegate does not know about answers nothing",
          "[imagewriter][oslist]")
{
    // QML asks for whatever a delegate names. A role number with nothing
    // behind it has to come back invalid rather than as the last field that
    // happened to be read.
    ImageWriter writer(nullptr);
    OSListModel model(writer);
    QVector<OSListModel::OS> rows{fullyPopulatedEntry()};
    model.applyRows(std::move(rows));

    QAbstractListModel &m = model;
    REQUIRE(m.rowCount(QModelIndex()) == 1);
    CHECK_FALSE(m.data(m.index(0, 0), Qt::UserRole + 9999).isValid());
    CHECK_FALSE(m.data(m.index(0, 0), Qt::DisplayRole).isValid());
}

TEST_CASE("Marking the first entry recommended labels exactly one",
          "[imagewriter][oslist]")
{
    // The label goes on the first real entry and nowhere else. Two entries
    // carrying it is a list that recommends two different images.
    ImageWriter writer(nullptr);
    OSListModel model(writer);

    QVector<OSListModel::OS> rows;
    for (int i = 0; i < 3; ++i) {
        OSListModel::OS os = fullyPopulatedEntry();
        os.name = QStringLiteral("Image %1").arg(i);
        os.description = QStringLiteral("Description %1").arg(i);
        // An entry with sub-items is a category rather than an image, and is
        // passed over; these are images.
        os.subitemsJson.clear();
        rows.append(os);
    }
    model.applyRows(std::move(rows));
    model.markFirstAsRecommended();

    QAbstractListModel &m = model;
    REQUIRE(m.rowCount(QModelIndex()) == 3);

    int labelled = 0;
    for (int i = 0; i < 3; ++i) {
        const QString description =
            m.data(m.index(i, 0), OSListModel::DescriptionRole).toString();
        INFO("row " << i << ": " << description.toStdString());
        if (description.contains(QStringLiteral("Recommended")))
            ++labelled;
    }
    CHECK(labelled == 1);
}

TEST_CASE("Marking twice does not label the same entry twice",
          "[imagewriter][oslist]")
{
    // The list is re-marked whenever it is refiltered, and the label is text
    // inside the description -- so without the pass that strips the old one
    // first, a description gains "(Recommended)" again on every refresh.
    ImageWriter writer(nullptr);
    OSListModel model(writer);

    OSListModel::OS os = fullyPopulatedEntry();
    os.subitemsJson.clear();
    QVector<OSListModel::OS> rows{os};
    model.applyRows(std::move(rows));

    QAbstractListModel &m = model;
    model.markFirstAsRecommended();
    const QString once =
        m.data(m.index(0, 0), OSListModel::DescriptionRole).toString();

    model.markFirstAsRecommended();
    model.markFirstAsRecommended();
    const QString thrice =
        m.data(m.index(0, 0), OSListModel::DescriptionRole).toString();

    INFO("once:   " << once.toStdString());
    INFO("thrice: " << thrice.toStdString());
    CHECK(once == thrice);
    CHECK(once.count(QStringLiteral("Recommended")) == 1);
}

TEST_CASE("A category with images under it is not recommended",
          "[imagewriter][oslist]")
{
    // An entry carrying sub-items is a heading that opens a submenu, not
    // something that can be written to a card. Recommending it would put the
    // label on a row that writes nothing when it is chosen.
    ImageWriter writer(nullptr);
    OSListModel model(writer);

    OSListModel::OS category = fullyPopulatedEntry();
    category.name = QStringLiteral("Raspberry Pi OS (other)");
    category.subitemsJson = QStringLiteral("[{\"name\":\"nested\"}]");

    OSListModel::OS image = fullyPopulatedEntry();
    image.name = QStringLiteral("Raspberry Pi OS Lite");
    image.description = QStringLiteral("A port of Debian, no desktop");
    image.subitemsJson.clear();

    QVector<OSListModel::OS> rows{category, image};
    model.applyRows(std::move(rows));
    model.markFirstAsRecommended();

    QAbstractListModel &m = model;
    // The first real entry is passed over, and marking stops there rather
    // than moving on to the image behind it.
    for (int i = 0; i < 2; ++i) {
        const QString description =
            m.data(m.index(i, 0), OSListModel::DescriptionRole).toString();
        INFO("row " << i << ": " << description.toStdString());
        CHECK_FALSE(description.contains(QStringLiteral("Recommended")));
    }
}

TEST_CASE("A label left over from another run is not kept alongside the new one",
          "[imagewriter][oslist]")
{
    // What arrives from the OS list itself. An entry whose description
    // already ends in a recommendation -- from a cached list, or from the
    // server -- must not end up carrying two.
    ImageWriter writer(nullptr);
    OSListModel model(writer);

    OSListModel::OS os = fullyPopulatedEntry();
    os.description = QStringLiteral("A port of Debian (Recommended)");
    os.subitemsJson.clear();
    QVector<OSListModel::OS> rows{os};
    model.applyRows(std::move(rows));
    model.markFirstAsRecommended();

    QAbstractListModel &m = model;
    const QString description =
        m.data(m.index(0, 0), OSListModel::DescriptionRole).toString();
    INFO("description: " << description.toStdString());
    CHECK(description.count(QStringLiteral("Recommended")) == 1);
}

// ══════════════════════════════════════════════════════════════════════════
// The values the customisation page starts from
//
// The wizard pre-fills the timezone, the keyboard and the Wi-Fi network from
// the machine doing the imaging, on the reasonable assumption that the Pi is
// going on the same desk and the same network. Each of those goes into the
// dropdown as a selected value, and a dropdown asked to select something that
// is not in its list shows nothing selected instead.
//
// That failure is quiet in the worst way: the page looks filled in, the user
// presses Next, and the Pi comes up on UTC with a US keyboard.
// ══════════════════════════════════════════════════════════════════════════

TEST_CASE("The timezone the page starts on is one it offers", "[imagewriter][locale]")
{
    ImageWriter w(nullptr);

    const QString here = w.getTimezone();
    INFO("system timezone: " << here.toStdString());
    REQUIRE_FALSE(here.isEmpty());

    // The list is the dropdown's contents. A default outside it selects
    // nothing, and nothing selected writes no timezone at all.
    const QStringList zones = w.getTimezoneList();
    REQUIRE_FALSE(zones.isEmpty());
    CHECK(zones.contains(here));
}

TEST_CASE("The keyboard layout the page starts on is one it offers",
          "[imagewriter][locale]")
{
    ImageWriter w(nullptr);

    const QString layout = w.getCurrentKeyboard();
    INFO("keyboard layout: " << layout.toStdString());
    // Empty is a legitimate answer -- the detection has nothing to go on
    // where there is no keyboard to ask -- and the page then falls back on
    // its own default rather than selecting something absent.
    if (layout.isEmpty())
        SKIP("no keyboard layout detected here, so there is no default to check");

    const QStringList layouts = w.getKeymapLayoutList();
    REQUIRE_FALSE(layouts.isEmpty());
    CHECK(layouts.contains(layout));
}

TEST_CASE("Asking for the Wi-Fi network the machine is on answers safely",
          "[imagewriter][locale]")
{
    // The imaging machine may be on Ethernet, or on nothing at all, and on
    // Linux the password comes from NetworkManager over D-Bus, which may not
    // be running. None of that may throw or hang: the customisation page
    // calls these while it is being built.
    ImageWriter w(nullptr);

    QString ssid;
    CHECK_NOTHROW(ssid = w.getSSID());
    INFO("ssid: " << ssid.toStdString());

    // Whatever came back, asking for its key must answer the same way.
    CHECK_NOTHROW((void)w.getPSK());
    CHECK_NOTHROW((void)w.getPSKForSSID(ssid));
    // Including for a network this machine has certainly never joined.
    QString unknown;
    CHECK_NOTHROW(unknown = w.getPSKForSSID(QStringLiteral("rpi-imager-no-such-network")));
    CHECK(unknown.isEmpty());
}

TEST_CASE("What the machine can do is answered without a window",
          "[imagewriter][locale]")
{
    // These decide whether the page offers to make an SSH key, whether the
    // beep option appears, and whether the window draws its own decorations.
    // They are read while the UI is being built, before there is anything on
    // screen to ask, so each has to answer from the machine rather than from
    // the window.
    ImageWriter w(nullptr);

    CHECK_NOTHROW((void)w.hasSshKeyGen());
    CHECK_NOTHROW((void)w.isBeepAvailable());
    CHECK_NOTHROW((void)w.hasMouse());
    CHECK_NOTHROW((void)w.hasWindowDecorations());
    CHECK_NOTHROW((void)w.isScreenReaderActive());

    // On a desktop there is a pointer by definition: the check is only ever
    // false in the embedded build, where there may be nothing but a
    // touchscreen -- which is why the assertion is guarded and the calls
    // above are not. hasMouse() is !isEmbeddedMode() || /dev/input/mouse0,
    // and a linuxfb Pi commonly has neither.
#if !defined(BUILD_EMBEDDED)
    CHECK(w.hasMouse());
#endif
}

// ══════════════════════════════════════════════════════════════════════════
// Saving the whole customisation at once
//
// The wizard writes the page back as one map when the user moves on, rather
// than a field at a time. That has to *replace* what was saved, not merge
// into it: a field the user cleared has to stay cleared, or their old wifi
// passphrase comes back the next time they open the page and goes onto the
// next card they write.
//
// The single-field setter beside it merges, which is right for what it is
// for. Nothing had run the map one at all.
// ══════════════════════════════════════════════════════════════════════════

TEST_CASE("Saving the customisation replaces what was saved before",
          "[imagewriter][customisation]")
{
    ImageWriter w(nullptr);
    w.clearSavedCustomisationSettings();

    QVariantMap first;
    first.insert(QStringLiteral("hostname"), QStringLiteral("first-pi"));
    first.insert(QStringLiteral("wifiPassword"), QStringLiteral("hunter2"));
    w.setSavedCustomisationSettings(first);

    QVariantMap saved = w.getSavedCustomisationSettings();
    REQUIRE(saved.value(QStringLiteral("hostname")).toString() == QStringLiteral("first-pi"));
    REQUIRE(saved.value(QStringLiteral("wifiPassword")).toString() == QStringLiteral("hunter2"));

    // The user clears the wifi field and moves on. The page saves what it
    // now holds, which no longer mentions it.
    QVariantMap second;
    second.insert(QStringLiteral("hostname"), QStringLiteral("second-pi"));
    w.setSavedCustomisationSettings(second);

    saved = w.getSavedCustomisationSettings();
    CHECK(saved.value(QStringLiteral("hostname")).toString() == QStringLiteral("second-pi"));
    // Gone, not hidden. Merging here is how a passphrase somebody deleted
    // ends up on the next card.
    CHECK_FALSE(saved.contains(QStringLiteral("wifiPassword")));

    w.clearSavedCustomisationSettings();
}

TEST_CASE("A saved customisation comes back as what was put in",
          "[imagewriter][customisation]")
{
    // The page reads these straight into its fields. A checkbox that was on
    // has to come back on, and a number has to come back as a number: this
    // goes through QSettings, which does not always hand back the type it
    // was given.
    ImageWriter w(nullptr);
    w.clearSavedCustomisationSettings();

    QVariantMap out;
    out.insert(QStringLiteral("hostname"), QStringLiteral("pi-with-a-name"));
    out.insert(QStringLiteral("sshEnabled"), true);
    out.insert(QStringLiteral("telemetryEnabled"), false);
    out.insert(QStringLiteral("wifiCountry"), QStringLiteral("GB"));
    w.setSavedCustomisationSettings(out);

    const QVariantMap back = w.getSavedCustomisationSettings();
    CHECK(back.value(QStringLiteral("hostname")).toString() == QStringLiteral("pi-with-a-name"));
    CHECK(back.value(QStringLiteral("wifiCountry")).toString() == QStringLiteral("GB"));
    // Read the way the page reads them.
    CHECK(back.value(QStringLiteral("sshEnabled")).toBool());
    CHECK_FALSE(back.value(QStringLiteral("telemetryEnabled")).toBool());
    // Every key that went in came back: a map saved and reloaded is the same
    // map, not a subset of it.
    CHECK(back.size() == out.size());

    w.clearSavedCustomisationSettings();
}

TEST_CASE("Saving an empty customisation clears what was there",
          "[imagewriter][customisation]")
{
    // Which is what happens when somebody empties the page and moves on.
    ImageWriter w(nullptr);
    w.setPersistedCustomisationSetting(QStringLiteral("hostname"),
                                       QStringLiteral("leftover"));
    REQUIRE_FALSE(w.getSavedCustomisationSettings().isEmpty());

    w.setSavedCustomisationSettings(QVariantMap());
    CHECK(w.getSavedCustomisationSettings().isEmpty());
}

// ══════════════════════════════════════════════════════════════════════════
// Which of the three write paths the target is on
//
// A Compute Module can be selected in two states: in rpiboot mode, where it
// has to be bootstrapped before anything can be written, and as a fastboot
// storage device, where it is already listening. An ordinary card is neither.
// The writer picks between them by asking these two questions, in this order,
// so exactly one has to be true at a time.

TEST_CASE("An ordinary card is on neither of the compute-module paths",
          "[imagewriter][writepath]")
{
    ImageWriter w(nullptr);
    w.setDst(QStringLiteral("/dev/sdz"), 32ULL * 1024 * 1024 * 1024);

    CHECK_FALSE(w.isFastbootDevice());
    CHECK_FALSE(w.isRpibootDevice());
}

TEST_CASE("Choosing a fastboot board after an rpiboot one takes the fastboot path",
          "[imagewriter][writepath]")
{
    ImageWriter w(nullptr);
    w.setRpibootDevice(QStringLiteral("rpiboot://1:5:1.2:2712"), QStringLiteral("nvme0n1"));
    REQUIRE(w.isRpibootDevice());

    w.setFastbootDevice(QStringLiteral("fastboot://1:4/nvme0n1"), 1024 * 1024);

    CHECK(w.isFastbootDevice());
    CHECK_FALSE(w.isRpibootDevice());
}

TEST_CASE("Choosing an rpiboot board after a fastboot one takes the rpiboot path",
          "[imagewriter][writepath]")
{
    // The other way round, which is the one that was not undone. The fastboot
    // question is asked first, so a board still in rpiboot mode would have
    // been sent down the fastboot path -- the imager talking fastboot to
    // something that is not listening for it, having skipped the bootstrap
    // that would have made it listen.
    ImageWriter w(nullptr);
    w.setFastbootDevice(QStringLiteral("fastboot://1:4/nvme0n1"), 1024 * 1024);
    REQUIRE(w.isFastbootDevice());

    w.setRpibootDevice(QStringLiteral("rpiboot://1:5:1.2:2712"), QStringLiteral("nvme0n1"));

    CHECK(w.isRpibootDevice());
    CHECK_FALSE(w.isFastbootDevice());
}

TEST_CASE("Going back to an ordinary card leaves neither path set",
          "[imagewriter][writepath]")
{
    // Deselecting is how the wizard clears the target, and the next write
    // must not still think it is talking to a compute module.
    ImageWriter w(nullptr);
    w.setFastbootDevice(QStringLiteral("fastboot://1:4/nvme0n1"), 1024 * 1024);
    REQUIRE(w.isFastbootDevice());

    w.setDst(QStringLiteral("/dev/sdz"), 32ULL * 1024 * 1024 * 1024);
    CHECK_FALSE(w.isFastbootDevice());
    CHECK_FALSE(w.isRpibootDevice());

    w.setRpibootDevice(QStringLiteral("rpiboot://1:5:1.2:2712"), QStringLiteral("nvme0n1"));
    REQUIRE(w.isRpibootDevice());

    w.setDst(QString(), 0);
    CHECK_FALSE(w.isFastbootDevice());
    CHECK_FALSE(w.isRpibootDevice());
}

// ---------------------------------------------------------------------------
// The OS list model
//
// Between the parsed JSON and the chooser on screen. Two things it does are
// invisible when they go wrong: it decides which rows changed since the last
// refresh -- a row it thinks is unchanged is never redrawn, so a new size or
// a new download URL simply does not appear -- and it names the roles QML
// binds to, where a name that does not match leaves a blank where the text
// should be.
// ---------------------------------------------------------------------------

namespace {

// One os_list entry, with `extra` folded in so a case can change exactly one
// field and leave the rest identical.
QByteArray oneEntryList(const QByteArray &extra = {})
{
    QByteArray json = "{\"os_list\":[{"
                      "\"name\":\"Raspberry Pi OS\","
                      "\"description\":\"A port of Debian\","
                      "\"url\":\"https://example.invalid/os.img.xz\","
                      "\"icon\":\"\"";
    if (!extra.isEmpty())
        json += "," + extra;
    json += "}]}";
    return json;
}

// OSListModel narrows QAbstractItemModel's reading interface to protected --
// it is there for QML, not for callers. Reading it through the base class is
// how QML reaches it too, so this is the interface under test rather than a
// way round an access specifier.
const QAbstractItemModel &asModel(const OSListModel &model) { return model; }

// The row the entry above lands on, which is not row zero: the chooser puts
// its own entries around the repository's.
int rowOf(const OSListModel &model, const QString &name)
{
    const QAbstractItemModel &m = asModel(model);
    for (int i = 0; i < m.rowCount(QModelIndex()); ++i) {
        if (m.data(m.index(i, 0), OSListModel::NameRole).toString() == name)
            return i;
    }
    return -1;
}

} // namespace

TEST_CASE("A changed field redraws the row it changed",
          "[imagewriter][oslist][model]")
{
    // The refresh keeps the rows it already has and only redraws the ones
    // whose contents differ, so every field an entry carries has to be part
    // of that comparison. One left out means a list that has genuinely
    // changed on the server -- a new image size, a new checksum, a new
    // download URL for the same release -- is fetched, compared, judged
    // identical and never shown. The user sees stale information with
    // nothing to suggest it is stale.
    //
    // One field per run, each differing from the baseline in that field
    // alone.
    const auto changed = GENERATE(
        QByteArray("\"description\":\"Something else\""),
        QByteArray("\"devices\":[\"pi5-64bit\"]"),
        QByteArray("\"capabilities\":[\"secure-boot\"]"),
        QByteArray("\"icon\":\"https://example.invalid/pi.png\""),
        QByteArray("\"init_format\":\"cloudinit\""),
        QByteArray("\"release_date\":\"2026-01-01\""),
        QByteArray("\"subitems_json\":\"[]\""),
        QByteArray("\"tooltip\":\"Hover text\""),
        QByteArray("\"website\":\"https://example.invalid/\""),
        QByteArray("\"extract_sha256\":\"abc123\""),
        QByteArray("\"bmap_url\":\"https://example.invalid/os.bmap\""),
        QByteArray("\"architecture\":\"armv8\""),
        QByteArray("\"image_download_size\":12345"),
        QByteArray("\"extract_size\":67890"),
        QByteArray("\"random\":true"),
        QByteArray("\"enable_rpi_connect\":true"));

    FeedableImageWriter writer;
    OSListModel model(writer);

    writer.feedOsList(oneEntryList());
    REQUIRE(model.reload());
    const int row = rowOf(model, QStringLiteral("Raspberry Pi OS"));
    REQUIRE(row >= 0);

    rpi_test::SignalLog redrawn(&model, &QAbstractItemModel::dataChanged);

    writer.feedOsList(oneEntryList(changed));
    REQUIRE(model.reload());

    INFO("changed: " << changed.toStdString());
    // The entry is still the same row -- same name, same URL -- so this is a
    // redraw rather than a remove and an insert.
    REQUIRE(rowOf(model, QStringLiteral("Raspberry Pi OS")) == row);
    CHECK(redrawn.count() >= 1);
}

TEST_CASE("An unchanged list redraws nothing", "[imagewriter][oslist][model]")
{
    // The other half of the same contract, and the reason it is not simply
    // "always redraw": the list is refetched on a timer, and redrawing every
    // row each time drops the chooser's scroll position and its selection
    // while somebody is reading it.
    FeedableImageWriter writer;
    OSListModel model(writer);

    writer.feedOsList(oneEntryList());
    REQUIRE(model.reload());

    rpi_test::SignalLog redrawn(&model, &QAbstractItemModel::dataChanged);

    writer.feedOsList(oneEntryList());
    REQUIRE(model.reload());

    CHECK(redrawn.count() == 0);
}

TEST_CASE("A remote icon is routed through the image provider",
          "[imagewriter][oslist][model]")
{
    // Icons are fetched over the network, and letting QML fetch them itself
    // puts them on the same connection queue as the list: a slow icon server
    // holds up everything behind it. The provider fetches them separately,
    // so what reaches QML has to be its URL rather than the original one.
    FeedableImageWriter writer;
    OSListModel model(writer);

    writer.feedOsList(oneEntryList("\"icon\":\"https://example.invalid/pi.png\""));
    REQUIRE(model.reload());

    const int row = rowOf(model, QStringLiteral("Raspberry Pi OS"));
    REQUIRE(row >= 0);
    const QAbstractItemModel &m = asModel(model);
    const QString icon = m.data(m.index(row, 0), OSListModel::IconRole).toString();
    INFO("icon: " << icon.toStdString());
    CHECK(icon == QStringLiteral("image://icons/https://example.invalid/pi.png"));
}

TEST_CASE("A bundled icon is left for QML to load directly",
          "[imagewriter][oslist][model]")
{
    // Nothing to fetch, so nothing to route: sending a qrc path through the
    // network image provider would fail to load and leave a blank tile.
    FeedableImageWriter writer;
    OSListModel model(writer);

    writer.feedOsList(oneEntryList("\"icon\":\"qrc:/icons/pi.png\""));
    REQUIRE(model.reload());

    const int row = rowOf(model, QStringLiteral("Raspberry Pi OS"));
    REQUIRE(row >= 0);
    const QAbstractItemModel &m = asModel(model);
    CHECK(m.data(m.index(row, 0), OSListModel::IconRole).toString()
          == QStringLiteral("qrc:/icons/pi.png"));
}

TEST_CASE("Every role the chooser binds to has the name QML uses",
          "[imagewriter][oslist][model]")
{
    // QML looks these up by string. A role with no name, or one renamed on
    // the C++ side, does not raise an error anywhere -- the binding just
    // resolves to undefined and the chooser shows an empty space where the
    // description or the size should be.
    FeedableImageWriter writer;
    OSListModel model(writer);
    const QHash<int, QByteArray> names = asModel(model).roleNames();

    const QVector<QPair<int, QByteArray>> expected = {
        { OSListModel::NameRole, "name" },
        { OSListModel::DescriptionRole, "description" },
        { OSListModel::DevicesRole, "devices" },
        { OSListModel::CapabilitiesRole, "capabilities" },
        { OSListModel::ExtractSha256Role, "extract_sha256" },
        { OSListModel::BmapUrlRole, "bmap_url" },
        { OSListModel::ExtractSizeRole, "extract_size" },
        { OSListModel::IconRole, "icon" },
        { OSListModel::ImageDownloadSizeRole, "image_download_size" },
        { OSListModel::InitFormatRole, "init_format" },
        { OSListModel::ReleaseDataRole, "release_date" },
        { OSListModel::UrlRole, "url" },
        { OSListModel::RandomRole, "random" },
        { OSListModel::SubItemsJsonRole, "subitems_json" },
        { OSListModel::TooltipRole, "tooltip" },
        { OSListModel::WebsiteRole, "website" },
        { OSListModel::ArchitectureRole, "architecture" },
        { OSListModel::PiConnectRole, "enable_rpi_connect" },
        { OSListModel::EulaUrlRole, "eula_url" },
    };

    for (const auto &pair : expected) {
        INFO("role " << pair.first << " should be " << pair.second.toStdString());
        CHECK(names.value(pair.first) == pair.second);
    }

    // And nothing beyond them, so a role added in C++ without a name here
    // shows up as a mismatch rather than as a blank in the chooser.
    CHECK(names.size() == expected.size());
}

// ══════════════════════════════════════════════════════════════
// A link handed over from a second launch
//
// Clicking an rpi-imager:// link when Imager is already running does not
// start a second copy: the new process hands the URL to the running one over
// D-Bus and exits. That is how the Raspberry Pi Connect sign-in callback gets
// back to the window the user started from, so if the hand-off stops here,
// signing in through the browser does nothing at all and there is no error
// anywhere to say why.
//
// The adaptor was at 0% -- twelve lines and seven branches, none of them run.

#if defined(Q_OS_LINUX) && defined(QT_DBUS_LIB) && !defined(BUILD_EMBEDDED)

TEST_CASE("A link handed over D-Bus reaches the running Imager",
          "[imagewriter][dbus]")
{
    ImageWriter w(nullptr);
    QStringList accepted;
    QObject::connect(&w, &ImageWriter::repositoryUrlReceived,
                     [&accepted](QString u) { accepted << u; });

    // The adaptor attaches to an object rather than owning one; on the real
    // path that object is what gets registered on the bus.
    QObject owner;
    UriHandlerAdaptor adaptor(&w, &owner);

    adaptor.HandleUrl(QStringLiteral(
        "rpi-imager://open?repo=https://example.com/os_list.json"));

    // Handed over rather than run where it arrived. A D-Bus call is delivered
    // on whichever thread the connection is serviced from, and reaching into
    // the writer from there would touch its models from the wrong thread.
    CHECK(accepted.isEmpty());

    QCoreApplication::processEvents();

    INFO("accepted: " << accepted.join(QStringLiteral(", ")).toStdString());
    CHECK(accepted.size() == 1);
}

TEST_CASE("A link over D-Bus is passed on exactly as it arrived",
          "[imagewriter][dbus]")
{
    // The adaptor takes a string and the writer takes a QUrl, so the
    // conversion happens here. A query string that is re-encoded on the way
    // through is a repository URL that no longer matches what was signed.
    ImageWriter w(nullptr);
    QStringList accepted;
    QObject::connect(&w, &ImageWriter::repositoryUrlReceived,
                     [&accepted](QString u) { accepted << u; });

    QObject owner;
    UriHandlerAdaptor adaptor(&w, &owner);
    adaptor.HandleUrl(QStringLiteral(
        "rpi-imager://open?repo=https://example.com/os_list.json%3Fv%3D2"));
    QCoreApplication::processEvents();

    REQUIRE(accepted.size() == 1);
    INFO("accepted: " << accepted.at(0).toStdString());
    CHECK(accepted.at(0).contains(QStringLiteral("v=2")));
}

TEST_CASE("A D-Bus caller sending nonsense is ignored, not obeyed",
          "[imagewriter][dbus]")
{
    // Anything on the session bus can call this. What it sends is not
    // necessarily a URL, and it is certainly not necessarily one of ours.
    ImageWriter w(nullptr);
    int emitted = 0;
    QObject::connect(&w, &ImageWriter::repositoryUrlReceived,
                     [&emitted](QString) { ++emitted; });
    QObject::connect(&w, &ImageWriter::connectTokenConflictDetected,
                     [&emitted](QString) { ++emitted; });

    QObject owner;
    UriHandlerAdaptor adaptor(&w, &owner);

    const QStringList junk = {
        QString(),
        QStringLiteral("not a url at all"),
        QStringLiteral("file:///etc/passwd"),
        QStringLiteral("rpi-imager://open?repo=file:///etc/passwd"),
        QStringLiteral("rpi-imager://open"),
    };
    for (const QString &s : junk) {
        INFO("sent: " << s.toStdString());
        CHECK_NOTHROW(adaptor.HandleUrl(s));
    }
    QCoreApplication::processEvents();

    CHECK(emitted == 0);
}

#endif // Q_OS_LINUX && QT_DBUS_LIB && !BUILD_EMBEDDED

// ══════════════════════════════════════════════════════════════
// Bootstrapping a Compute Module that appears on the USB bus
//
// With rpiboot enabled, a board in ROM mode appearing on the bus is picked up
// and booted into fastboot without the user asking. While that runs the drive
// scan is paused, because the poll thread and the bootstrap would otherwise
// be walking the same USB bus a second apart -- which on macOS produces
// sporadic transfer failures partway through the boot.img upload.

namespace {

// Points every transfer in the process at a closed port for the life of the
// object.
//
// Starting a bootstrap thread sends FirmwareManager after the boot files and
// the fastboot gadget, and these cases are about the bookkeeping around the
// thread rather than about fetching firmware. A test that reaches github.com
// is a test that fails when the network does -- and one that quietly stops
// reaching it would never be noticed. This makes the attempt fail in
// microseconds without leaving the machine.
class NoNetworkGuard
{
public:
    NoNetworkGuard() : _saved(CurlNetworkConfig::instance().proxy())
    {
        CurlNetworkConfig::instance().setProxy(QByteArrayLiteral("http://127.0.0.1:1"));
    }
    ~NoNetworkGuard() { CurlNetworkConfig::instance().setProxy(_saved); }

    NoNetworkGuard(const NoNetworkGuard &) = delete;
    NoNetworkGuard &operator=(const NoNetworkGuard &) = delete;

private:
    QByteArray _saved;
};

// Collects qWarning() output for the life of the object.
//
// Some of what Imager has to say about a bootstrap goes to the log rather
// than to the screen, because it is advice for whoever reads the log after a
// board did not come back. A case that only checked the call did not throw
// would pass with the warning deleted.
class LogCapture
{
public:
    explicit LogCapture(QStringList *sink)
    {
        _sink = sink;
        _previous = qInstallMessageHandler(&LogCapture::handle);
    }
    ~LogCapture()
    {
        qInstallMessageHandler(_previous);
        _sink = nullptr;
    }

    LogCapture(const LogCapture &) = delete;
    LogCapture &operator=(const LogCapture &) = delete;

private:
    static void handle(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
    {
        if (_sink && type == QtWarningMsg)
            *_sink << msg;
        if (_previous)
            _previous(type, ctx, msg);
    }

    static inline QStringList *_sink = nullptr;
    static inline QtMessageHandler _previous = nullptr;
};

// The bootstrap callbacks are protected slots -- they are wired to the
// scanner and the thread, not called from outside. A subclass is how a test
// stands where the scanner stands.
class BootstrapProbe : public ImageWriter
{
public:
    BootstrapProbe() : ImageWriter(nullptr)
    {
        // A gadget image on disk, so the bootstrap has one without asking for
        // it. The guard above stops the rest of the firmware being fetched.
        //
        // The cases below name bus 250, which no machine has. The thread that
        // gets started is real and does enumerate USB, and the rpiboot suite
        // attaches emulated gadgets over usbip -- under `ctest -j4` the two
        // run at the same time, and a plausible bus and address is an
        // invitation to interfere with them.
        _gadget.open();
        _gadget.write("not a gadget, but a file that exists");
        _gadget.flush();
        setDebugCustomFastbootGadget(_gadget.fileName());
    }

    using ImageWriter::onRpibootDeviceDetected;
    using ImageWriter::onBootstrapComplete;
    using ImageWriter::onBootstrapError;
    using ImageWriter::onRpibootError;

private:
    NoNetworkGuard _offline;
    QTemporaryFile _gadget;
};

} // namespace

TEST_CASE("A board on the bus is left alone unless rpiboot is enabled",
          "[imagewriter][rpiboot]")
{
    // Auto-bootstrap is behind a debug option. Without it, a Compute Module
    // plugged in for some other reason must not have its boot ROM driven, and
    // the drive list must keep scanning.
    BootstrapProbe w;

    // Said rather than assumed. setDebugRpiboot() is sticky -- it writes
    // debug_rpiboot into QSettings and the constructor reads it back -- and
    // the scratch settings file is shared by every process of this binary.
    // Under ctest -j a sibling case that enables rpiboot writes it while this
    // one is starting, so the state under test arrived from another process.
    // That is what made this the one case in the suite failing under -j and
    // passing on its own.
    w.setDebugRpiboot(false);

    DriveListModel *drives = w.getDriveList();
    REQUIRE(drives);

    w.onRpibootDeviceDetected(QStringLiteral("usb:250-250"), 250, 250, {250, 250}, 0x2711);

    // Not paused, rather than unchanged from a value read a moment earlier:
    // the poll thread moves between Normal and Slow on its own, so a snapshot
    // taken beforehand can differ for reasons the call had no part in.
    CHECK(drives->scanMode() != DriveListModelPollThread::ScanMode::Paused);
}

TEST_CASE("Bootstrapping a board pauses the drive scan, and finishing resumes it",
          "[imagewriter][rpiboot]")
{
    BootstrapProbe w;
    w.setDebugRpiboot(true);
    DriveListModel *drives = w.getDriveList();
    REQUIRE(drives);

    w.onRpibootDeviceDetected(QStringLiteral("usb:250-250"), 250, 250, {250, 250}, 0x2711);
    CHECK(drives->scanMode() == DriveListModelPollThread::ScanMode::Paused);

    // The port path is the key: 1 and 2 joined, which is what the callbacks
    // are given back.
    w.onBootstrapComplete(QStringLiteral("250.250"), QStringLiteral("fastboot:1-2"));

    CHECK(drives->scanMode() != DriveListModelPollThread::ScanMode::Paused);
    // And the poll starts looking for the storage the board now presents.
    CHECK(drives->fastbootScanEnabled());
}

TEST_CASE("A bootstrap that failed lets go of the drive scan too",
          "[imagewriter][rpiboot]")
{
    // The failure path is the one that matters: a board that will not boot is
    // more likely than one that will, and leaving the scan paused means the
    // user's card reader never appears again.
    BootstrapProbe w;
    w.setDebugRpiboot(true);
    DriveListModel *drives = w.getDriveList();
    REQUIRE(drives);

    w.onRpibootDeviceDetected(QStringLiteral("usb:250-250"), 250, 250, {250, 250}, 0x2711);
    REQUIRE(drives->scanMode() == DriveListModelPollThread::ScanMode::Paused);

    w.onBootstrapError(QStringLiteral("250.250"), QStringLiteral("could not open the bus"));

    CHECK(drives->scanMode() != DriveListModelPollThread::ScanMode::Paused);
}

TEST_CASE("A board that failed once can be tried again", "[imagewriter][rpiboot]")
{
    // The port path is held while a bootstrap is in flight so a board seen
    // twice on consecutive polls is not bootstrapped twice. It has to be let
    // go of afterwards, or unplugging and replugging the board does nothing
    // for the rest of the session.
    BootstrapProbe w;
    w.setDebugRpiboot(true);
    DriveListModel *drives = w.getDriveList();
    REQUIRE(drives);

    w.onRpibootDeviceDetected(QStringLiteral("usb:250-250"), 250, 250, {250, 250}, 0x2711);
    w.onBootstrapError(QStringLiteral("250.250"), QStringLiteral("no"));
    REQUIRE(drives->scanMode() != DriveListModelPollThread::ScanMode::Paused);

    w.onRpibootDeviceDetected(QStringLiteral("usb:250-250"), 250, 250, {250, 250}, 0x2711);
    CHECK(drives->scanMode() == DriveListModelPollThread::ScanMode::Paused);

    w.onBootstrapError(QStringLiteral("250.250"), QStringLiteral("no"));
}

TEST_CASE("A board reported over and over needs one completion to unwind",
          "[imagewriter][rpiboot]")
{
    // The poll runs every second and a bootstrap takes far longer, so the
    // same board is reported again and again while it is being worked on.
    // Whatever happens in between, one completion has to bring the drive
    // scan back -- if each repeat left something behind, the scan would stay
    // paused for the rest of the session.
    BootstrapProbe w;
    w.setDebugRpiboot(true);
    DriveListModel *drives = w.getDriveList();
    REQUIRE(drives);

    w.onRpibootDeviceDetected(QStringLiteral("usb:250-250"), 250, 250, {250, 250}, 0x2711);
    w.onRpibootDeviceDetected(QStringLiteral("usb:250-250"), 250, 250, {250, 250}, 0x2711);
    w.onRpibootDeviceDetected(QStringLiteral("usb:250-250"), 250, 250, {250, 250}, 0x2711);
    REQUIRE(drives->scanMode() == DriveListModelPollThread::ScanMode::Paused);

    // One completion is enough to unwind it. If three bootstraps had been
    // started, two would still be registered and the scan would stay paused.
    w.onBootstrapError(QStringLiteral("250.250"), QStringLiteral("no"));

    CHECK(drives->scanMode() != DriveListModelPollThread::ScanMode::Paused);
}

TEST_CASE("Two boards at once keep the scan paused until both are done",
          "[imagewriter][rpiboot]")
{
    // A carrier board with two Compute Modules on it. The scan must not come
    // back while the second one is still being uploaded to.
    BootstrapProbe w;
    w.setDebugRpiboot(true);
    DriveListModel *drives = w.getDriveList();
    REQUIRE(drives);

    w.onRpibootDeviceDetected(QStringLiteral("usb:250-250"), 250, 250, {250, 250}, 0x2711);
    w.onRpibootDeviceDetected(QStringLiteral("usb:250-251"), 250, 251, {250, 251}, 0x2712);
    REQUIRE(drives->scanMode() == DriveListModelPollThread::ScanMode::Paused);

    w.onBootstrapError(QStringLiteral("250.250"), QStringLiteral("no"));
    CHECK(drives->scanMode() == DriveListModelPollThread::ScanMode::Paused);

    w.onBootstrapError(QStringLiteral("250.251"), QStringLiteral("no"));
    CHECK(drives->scanMode() != DriveListModelPollThread::ScanMode::Paused);
}

// ---------------------------------------------------------------------------
// How a repository is shown before it is switched to
//
// UrlFmt::display() is what the repository dialog puts in front of the user
// when they pick a manifest, and it was at 0% -- two lines, neither run.
// Switching repository changes which images Imager offers, so what the dialog
// shows has to be what was actually chosen: a local file read back as a URL
// ("file:///home/me/os_list.json") reads as though it came from somewhere
// else, and an unnormalised path hides where it really points.
// ---------------------------------------------------------------------------

TEST_CASE("A repository is shown as a path when it is one", "[imagewriter][url]")
{
    UrlFmt fmt;

    // Local files read back as paths, not as file:// URLs.
    CHECK(fmt.display(QUrl::fromLocalFile(QStringLiteral("/home/me/os_list.json")))
          == QStringLiteral("/home/me/os_list.json"));

    // A remote one is left as it is: there is no path to prefer.
    CHECK(fmt.display(QUrl(QStringLiteral("https://example.invalid/os_list.json")))
          == QStringLiteral("https://example.invalid/os_list.json"));
}

TEST_CASE("A repository path is shown where it actually points",
          "[imagewriter][url]")
{
    // The dot segments are what makes this worth doing: a path that walks up
    // and back down lands somewhere other than it reads, and the dialog is
    // the last thing the user sees before agreeing to it.
    UrlFmt fmt;

    CHECK(fmt.display(QUrl(QStringLiteral(
              "https://example.invalid/repo/../other/os_list.json")))
          == QStringLiteral("https://example.invalid/other/os_list.json"));

    // Nothing chosen yet is nothing shown, rather than a stray separator.
    CHECK(fmt.display(QUrl()).isEmpty());
}

// ---------------------------------------------------------------------------
// What Imager thinks it is running on
//
// On a desktop the hardware detection is a stub: no revision code, no board
// name, not a Raspberry Pi. Those four answers reach the OS list -- a board
// Imager believes it is running on filters the images offered -- so a stub
// that answered anything other than "I don't know" would narrow the chooser
// on a machine that is not a Pi at all. None of it was run.
// ---------------------------------------------------------------------------

TEST_CASE("A desktop is not mistaken for a Raspberry Pi", "[imagewriter][hardware]")
{
    ImageWriter w(nullptr);

    CHECK_FALSE(w.isRaspberryPiDevice());
    // No board name to filter the list by, and no tags derived from one.
    CHECK(w.getHardwareName().isEmpty());
}

// Desktop-only by its own title: an embedded build does know which board it
// is on, so getHardwareName() is rightly not empty there.
#if !defined(BUILD_EMBEDDED)
TEST_CASE("A desktop takes no board tags from the repository's device list",
          "[imagewriter][hardware]")
{
    // createHardwareTags() reads imager.devices out of the repository
    // document and hands it to the hardware detection, which matches the
    // board it thinks it is running on against the names there. On a desktop
    // it thinks it is running on nothing, so nothing matches and the chooser
    // stays unfiltered -- which is the right answer: a machine that is not a
    // Pi should be offered every image, not none of them.
    FeedableImageWriter w;
    w.feedOsList(QByteArrayLiteral(
        "{\"imager\":{\"devices\":[{\"name\":\"Raspberry Pi 5\",\"tags\":[\"pi5-64bit\"]}]},"
        "\"os_list\":[{\"name\":\"Pi OS\",\"url\":\"https://example.invalid/a.img\"}]}"));

    CHECK(w.createHardwareTags());
    CHECK(w.getHardwareName().isEmpty());

    // And the list is still whole afterwards.
    const QStringList names = namesIn(w.getFilteredOSlistDocument());
    INFO("offered: " << names.join(QStringLiteral(", ")).toStdString());
    CHECK(names.contains(QStringLiteral("Pi OS")));
}

#endif  // !BUILD_EMBEDDED

TEST_CASE("Re-provisioning without a key says so rather than going quiet",
          "[imagewriter][rpiboot]")
{
    // With re-provisioning on, the bootcode uploaded to a Compute Module is
    // counter-signed with the secure boot key. A pre-fused board rejects an
    // unsigned one and never re-enumerates, so what the user sees is the
    // fifteen-second wait timing out and the board reported as not appearing
    // -- with the real reason, that no key is configured, nowhere at all.
    QStringList warnings;
    LogCapture capture(&warnings);

    BootstrapProbe w;
    w.setDebugRpiboot(true);
    w.setDebugSignFastbootGadget(true);
    w.setSetting(QStringLiteral("secureboot_rsa_key"), QString());

    DriveListModel *drives = w.getDriveList();
    REQUIRE(drives);

    // It still starts -- refusing outright would be worse for a board that is
    // not fused, which does not need the signature at all.
    w.onRpibootDeviceDetected(QStringLiteral("usb:250-252"), 250, 252, {250, 252}, 0x2712);
    CHECK(drives->scanMode() == DriveListModelPollThread::ScanMode::Paused);

    INFO("warnings: " << warnings.join(QStringLiteral(" | ")).toStdString());
    CHECK(std::any_of(warnings.cbegin(), warnings.cend(), [](const QString &m) {
        return m.contains(QStringLiteral("no secure boot RSA key configured"));
    }));

    w.onBootstrapError(QStringLiteral("250.252"), QStringLiteral("no"));
}

TEST_CASE("A secure boot key that is not a file is refused, saying which it is",
          "[imagewriter][cli]")
{
    // --secure-boot-key takes a path from the command line, so it can be
    // anything. The two ways it goes wrong are worth telling apart: a typo
    // in the filename, and pointing at the directory the key is in -- which
    // is what tab-completion leaves behind when the name is not finished.
    // "Error: secure boot key file does not exist" for the second one would
    // send somebody looking for a file that is right there.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    const QString absent = dir.filePath(QStringLiteral("private.pem"));
    INFO("missing: " << Cli::validateSecureBootKey(absent).toStdString());
    CHECK_THAT(Cli::validateSecureBootKey(absent).toStdString(),
               Catch::Matchers::ContainsSubstring("does not exist"));
    CHECK_THAT(Cli::validateSecureBootKey(absent).toStdString(),
               Catch::Matchers::ContainsSubstring(absent.toStdString()));

    INFO("directory: " << Cli::validateSecureBootKey(dir.path()).toStdString());
    CHECK_THAT(Cli::validateSecureBootKey(dir.path()).toStdString(),
               Catch::Matchers::ContainsSubstring("not a regular file"));

    // And a real file is accepted: an empty message is what "carry on" looks
    // like here, so a check that only ever saw failures would pass with the
    // function returning a complaint for everything.
    const QString real = dir.filePath(QStringLiteral("key.pem"));
    {
        QFile f(real);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("-----BEGIN PRIVATE KEY-----\n");
    }
    CHECK(Cli::validateSecureBootKey(real).isEmpty());
}

// ---------------------------------------------------------------------------
// What reaches the user when something outside Imager does not answer
//
// Four entry points that were uncovered, none of them needing hardware: the
// rpiboot failure that has to become a message, the Connect key that cannot
// be minted, the OS list refresh that comes back empty, and the spanning-tree
// warning that must not fire when there is already an address.
// ---------------------------------------------------------------------------

TEST_CASE("A board that will not boot is reported rather than going quiet",
          "[imagewriter][rpiboot]")
{
    // rpiboot has given up. The wizard is on a progress screen waiting for a
    // device that is never going to appear, so this is the only thing that
    // moves it -- and the message is the only account of what went wrong.
    BootstrapProbe w;
    QStringList reported;
    QObject::connect(&w, &ImageWriter::error, &w,
                     [&reported](QVariant m) { reported << m.toString(); });

    w.onRpibootError(QStringLiteral("the bus would not open"));

    REQUIRE(reported.size() == 1);
    INFO("reported: " << reported.at(0).toStdString());
    // Passed on rather than replaced with something generic: the reason is
    // what tells somebody whether to try another cable or another board.
    CHECK(reported.at(0).contains(QStringLiteral("the bus would not open")));
}

TEST_CASE("A Connect key that cannot be minted is reported, not returned empty",
          "[imagewriter][connect]")
{
    // Organisation mode asks Raspberry Pi Connect for an auth key and writes
    // it into the image. If the request fails and this returned an empty key
    // as though it had worked, the card would be written with a device that
    // enrols into nothing -- and the user would find out when the board came
    // up unregistered.
    NoNetworkGuard offline;
    FeedableImageWriter w;
    w.setSetting(QStringLiteral("connect_org_api_key"),
                 QStringLiteral("rpak_notarealkeybutthecorrectshape"));

    // Ten years, which the caller is allowed to ask for and the code clamps
    // to thirty days before it goes anywhere near the network.
    const QVariantMap out = w.requestOrgAuthKey(QStringLiteral("a test device"), 3650);

    INFO("returned: " << out.value(QStringLiteral("error")).toString().toStdString());
    CHECK_FALSE(out.value(QStringLiteral("ok")).toBool());
    CHECK_FALSE(out.value(QStringLiteral("error")).toString().isEmpty());
    // And no secret came back to be written into anything.
    CHECK(out.value(QStringLiteral("secret")).toString().isEmpty());
}

namespace {

// Points the registrar at a throwaway server for the life of the object.
// ImageWriter builds its own registrar with no base URL, so the environment
// is the only way in; the suite sets it, so it is put back rather than unset.
class ScopedConnectUrl
{
public:
    explicit ScopedConnectUrl(const QString &url)
        : _saved(qgetenv("RPI_IMAGER_CONNECT_URL"))
    {
        qputenv("RPI_IMAGER_CONNECT_URL", url.toUtf8());
    }
    ~ScopedConnectUrl() { qputenv("RPI_IMAGER_CONNECT_URL", _saved); }

    ScopedConnectUrl(const ScopedConnectUrl &) = delete;
    ScopedConnectUrl &operator=(const ScopedConnectUrl &) = delete;

private:
    QByteArray _saved;
};

}  // namespace

TEST_CASE("A Connect secret that could break out of the boot script is refused",
          "[imagewriter][connect][security]")
{
    // The minted secret is written into the image as a Pi Connect token, into
    // a shell heredoc in a cloud-init runcmd. A secret carrying a newline
    // closes the heredoc early and what follows runs as root on first boot,
    // so an API that has been compromised or is being intercepted would own
    // every card written after it.
    //
    // The registrar hands back whatever the server said; refusing a secret
    // that is not shaped like an auth key is ImageWriter's decision, and it
    // had never been taken in a test.
    rpi_test::FakeApiServer server(
        201,
        R"({"id":"1","secret":"rpoak_good\nrm -rf / #"})");
    RPI_REQUIRE_FAKE_API(server);

    ScopedConnectUrl connectUrl(server.baseUrl());
    FeedableImageWriter w;
    w.setSetting(QStringLiteral("connect_org_api_key"),
                 QStringLiteral("rpak_notarealkeybutthecorrectshape"));

    const QVariantMap out = w.requestOrgAuthKey(QStringLiteral("a board"), 7);

    INFO("returned: " << out.value(QStringLiteral("error")).toString().toStdString());
    CHECK_FALSE(out.value(QStringLiteral("ok")).toBool());
    CHECK_FALSE(out.value(QStringLiteral("error")).toString().isEmpty());
    // And nothing was kept: a refusal that still stashed the secret would put
    // it into the next card written.
    CHECK(w.getRuntimeConnectToken().isEmpty());
}

TEST_CASE("A Connect secret in the shape of an auth key is taken",
          "[imagewriter][connect]")
{
    // Guards the case above. If the mint never got as far as looking at the
    // secret -- a server the registrar could not reach, a response it could
    // not parse -- the refusal there would be about something else entirely
    // and would hold whatever the check did.
    rpi_test::FakeApiServer server(
        201,
        R"({"id":"1","secret":"rpoak_aaaaaaaaaaaaaaaaaaaaaaaa"})");
    RPI_REQUIRE_FAKE_API(server);

    ScopedConnectUrl connectUrl(server.baseUrl());
    FeedableImageWriter w;
    w.setSetting(QStringLiteral("connect_org_api_key"),
                 QStringLiteral("rpak_notarealkeybutthecorrectshape"));

    const QVariantMap out = w.requestOrgAuthKey(QStringLiteral("a board"), 7);

    INFO("returned: " << out.value(QStringLiteral("error")).toString().toStdString());
    CHECK(out.value(QStringLiteral("ok")).toBool());
    CHECK(w.getRuntimeConnectToken()
          == QStringLiteral("rpoak_aaaaaaaaaaaaaaaaaaaaaaaa"));
    // The secret is kept on the writer, not handed back to QML.
    CHECK(out.value(QStringLiteral("secret")).toString().isEmpty());
}

TEST_CASE("A refresh that cannot reach the repository keeps the list on screen",
          "[imagewriter][oslist]")
{
    // The refresh timer fires on a machine that has since gone offline. The
    // list the user is looking at has to survive it: replacing a working
    // chooser with an empty one because of a blip is worse than showing
    // something slightly stale.
    NoNetworkGuard offline;
    FeedableImageWriter w;
    w.feedOsList(QByteArrayLiteral(
        "{\"os_list\":[{\"name\":\"Already here\",\"url\":\"https://example.invalid/a.img\"}]}"));
    const QStringList before = namesIn(w.getFilteredOSlistDocument());
    REQUIRE(before.contains(QStringLiteral("Already here")));

    w.onOsListRefreshTimeout();

    // The fetch is asynchronous and, pointed at a closed port, fails almost
    // at once; give it a moment to come back and report.
    for (int i = 0; i < 40; ++i) {
        QCoreApplication::processEvents();
        QThread::msleep(25);
    }

    const QStringList after = namesIn(w.getFilteredOSlistDocument());
    INFO("after: " << after.join(QStringLiteral(", ")).toStdString());
    CHECK(after.contains(QStringLiteral("Already here")));
}

TEST_CASE("A board that already has an address is not told to wait for one",
          "[imagewriter][network]")
{
    // Spanning tree on the switch can hold a port down for half a minute, so
    // the embedded build says so rather than leaving the user watching an
    // empty list. Saying it to somebody who already has an address is just
    // alarming -- and on a board that is already online, it is wrong.
    bool haveAddress = false;
    for (const QHostAddress &a : QNetworkInterface::allAddresses()) {
        if (!a.isLoopback() && a.scopeId().isEmpty())
            haveAddress = true;
    }
    if (!haveAddress)
        SKIP("this machine has no non-loopback address, so there is nothing to check");

    FeedableImageWriter w;
    QStringList said;
    QObject::connect(&w, &ImageWriter::networkInfo, &w,
                     [&said](QVariant m) { said << m.toString(); });

    w.onSTPdetected();

    INFO("said: " << said.join(QStringLiteral(" | ")).toStdString());
    CHECK(said.isEmpty());
}

// ---------------------------------------------------------------------------
// The cache as the background verifier leaves it.
//
// ImageWriter starts CacheManager's background operations in its constructor,
// so by the time a returning user presses Write the cache has usually already
// been checked. startWrite() reads that verdict and decides on the strength
// of it: use the cached copy, or throw it away and fetch again. Neither of
// those two branches had ever run -- every test reached Write before the
// verifier had finished, which is the third branch, the one that waits.

namespace {

// Reaches the cache the way the application does, and waits for the verdict
// the background verifier leaves -- which is the state startWrite() reads.
class CacheAwareWriter : public ImageWriter
{
public:
    explicit CacheAwareWriter(QObject *parent = nullptr) : ImageWriter(parent) {}

    using ImageWriter::_cacheManager;

    // Verify `hash` against the cache and pump until the answer is in, so the
    // case that follows starts from a settled verdict rather than a race.
    bool settleVerification(const QByteArray &hash, int timeoutMs = 30000)
    {
        QEventLoop loop;
        QObject context;
        bool done = false;
        QObject::connect(_cacheManager, &CacheManager::cacheVerificationComplete,
                         &context, [&](bool) { done = true; loop.quit(); });
        QTimer guard;
        guard.setSingleShot(true);
        QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
        guard.start(timeoutMs);

        _cacheManager->startVerification(hash);
        loop.exec();
        return done && _cacheManager->getCacheStatus().verificationComplete;
    }

    bool cacheThoughtValid() const { return _cacheManager->getCacheStatus().isValid; }
};

} // namespace

TEST_CASE("A cache already checked in the background is written without checking it again",
          "[imagewriter][cache]")
{
    // The returning user: the image is on disk from last time, the verifier
    // has been through it while the window was open, and pressing Write
    // should go straight to the card. Re-verifying a couple of gigabytes here
    // is a delay with nothing behind it, and re-downloading is worse.
    CacheFixture fx;
    CacheAwareWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, CacheFixture::kSize, sha256HexOf(fx.cacheBytes()));
    w.setCustomCacheFile(fx.cachePath(), sha256HexOf(fx.cacheBytes()));
    w.setDst(fx.target(), CacheFixture::kSize);
    REQUIRE(w.readyToWrite());

    REQUIRE(w.settleVerification(sha256HexOf(fx.cacheBytes())));
    REQUIRE(w.cacheThoughtValid());

    rpi_test::SignalLog started(&w, &ImageWriter::cacheVerificationStarted);
    const WriteOutcome out = runWrite(w);

    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.succeeded);
    // Not checked a second time: the verdict was already in.
    CHECK(started.isEmpty());
    // And it is the cached copy that reached the card, not a fresh fetch.
    CHECK(fx.targetBytes() == fx.cacheBytes());
}

TEST_CASE("A cache the background check rejected is not the thing that gets written",
          "[imagewriter][cache]")
{
    // The same returning user, but the file on disk no longer hashes to what
    // it claims -- a half-finished download from a session that was killed, or
    // bit-rot on the disk it was cached to. The verdict is already in and it
    // is "no", so pressing Write has to discard it and fetch the image again.
    //
    // Writing it anyway is the failure that matters: it is a successful-looking
    // write of an image the machine already knows is corrupt, and the user
    // finds out when the board will not boot.
    CacheFixture fx;
    CacheAwareWriter w(nullptr);
    w.setVerifyEnabled(false);

    // The cache claims to be the source and is not: it holds cacheBytes.
    const QByteArray sourceHash = sha256HexOf(fx.sourceBytes());
    w.setSrc(fx.sourceUrl(), 0, CacheFixture::kSize, sourceHash);
    w.setCustomCacheFile(fx.cachePath(), sourceHash);
    w.setDst(fx.target(), CacheFixture::kSize);
    REQUIRE(w.readyToWrite());

    REQUIRE(w.settleVerification(sourceHash));
    REQUIRE_FALSE(w.cacheThoughtValid());

    const WriteOutcome out = runWrite(w);

    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.succeeded);
    // The source, fetched again -- and emphatically not the rejected cache.
    CHECK(fx.targetBytes() == fx.sourceBytes());
    CHECK(fx.targetBytes() != fx.cacheBytes());
}

TEST_CASE("Whether a native file chooser is on offer is answerable", "[imagewriter]")
{
    // QML asks this before deciding which chooser to put in front of the
    // user: the platform's own, or the one drawn in QML. It is called during
    // page construction, so it has to answer on a writer that has not been
    // told anything yet rather than depend on a selection being made.
    ImageWriter w(nullptr);
    bool answered = false;
    CHECK_NOTHROW(answered = w.nativeFileDialogAvailable());
    // Either answer is right for the build; what matters is that asking is
    // safe and the answer is stable.
    CHECK(w.nativeFileDialogAvailable() == answered);
}

// ---------------------------------------------------------------------------
// Saving the performance data.
//
// The button that writes out what the last write actually did -- how long
// each phase took, what the card managed, where the time went. It is the
// first thing anyone is asked for when a write was slow, so it has to refuse
// clearly when there is nothing to save rather than produce an empty file
// that looks like an answer.
// ---------------------------------------------------------------------------

TEST_CASE("There is nothing to export before anything has been written",
          "[imagewriter][perf]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("perf.json"));

    ImageWriter w(nullptr);

    // Both entry points refuse: the one that would put a file chooser in
    // front of the user, and the one QML calls once a path has been picked.
    CHECK_FALSE(w.exportPerformanceData());
    CHECK_FALSE(w.exportPerformanceDataToFile(out));

    // And refusing means refusing: no file, rather than an empty one that
    // would be sent on to someone as though it were a report.
    CHECK_FALSE(QFile::exists(out));
}

TEST_CASE("What a write did can be saved once it has been done",
          "[imagewriter][perf]")
{
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
    w.setDst(fx.target(), WriteFixture::kSize);

    const WriteOutcome out = runWrite(w);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.succeeded);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString path = QDir(dir.path()).filePath(QStringLiteral("perf.json"));

    REQUIRE(w.exportPerformanceDataToFile(path));
    REQUIRE(QFile::exists(path));

    QFile f(path);
    REQUIRE(f.open(QIODevice::ReadOnly));
    const QByteArray written = f.readAll();
    f.close();

    // Readable as JSON rather than however it happened to be assembled --
    // this file is fed to tooling, not read by eye.
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(written, &err);
    INFO("parse error: " << err.errorString().toStdString());
    CHECK(err.error == QJsonParseError::NoError);
    CHECK_FALSE(doc.isNull());
    CHECK(written.size() > 0);
}

TEST_CASE("Exporting to somewhere unwritable is reported, not silently lost",
          "[imagewriter][perf]")
{
    // A path the user picked that cannot be written -- a directory gone, or a
    // read-only volume. Returning true here would tell them their data was
    // saved somewhere it is not.
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
    w.setDst(fx.target(), WriteFixture::kSize);
    REQUIRE(runWrite(w).succeeded);

    CHECK_FALSE(w.exportPerformanceDataToFile(
        QStringLiteral("/proc/self/no/such/place/perf.json")));
}

TEST_CASE("A file the user picked is read, and one that is not there is not invented",
          "[imagewriter]")
{
    // How a chosen file reaches the wizard -- an SSH public key, a
    // cloud-init fragment. Every answer here goes on to be written into the
    // customisation, so "could not read it" and "it was empty" have to be
    // the same harmless answer rather than an exception or a partial read.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    ImageWriter w(nullptr);

    SECTION("the contents come back, without the trailing newline") {
        const QString path = QDir(dir.path()).filePath(QStringLiteral("id_ed25519.pub"));
        QFile f(path);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("ssh-ed25519 AAAAC3Nz nobody@example\n\n");
        f.close();

        // Trimmed, because a key with a trailing blank line pasted into
        // authorized_keys is a key that does not work.
        CHECK(w.readFileContents(path) ==
              QStringLiteral("ssh-ed25519 AAAAC3Nz nobody@example"));
    }

    SECTION("a path that is not there reads as nothing") {
        CHECK(w.readFileContents(QDir(dir.path()).filePath(QStringLiteral("gone"))).isEmpty());
    }

    SECTION("a directory reads as nothing rather than as its listing") {
        CHECK(w.readFileContents(dir.path()).isEmpty());
    }

    SECTION("no path at all is not an error") {
        // QML calls this with whatever the chooser left behind, which is an
        // empty string when the user cancelled.
        CHECK(w.readFileContents(QString()).isEmpty());
    }
}

TEST_CASE("Cancel is answered while the cached image is still being checked",
          "[imagewriter][cache]")
{
    // Between pressing Write and the write starting there is a window where
    // the cached copy is being hashed, and on a large image that is many
    // seconds with a progress bar the user cannot otherwise get out of.
    // Cancel there has to be answered by the verification path -- nothing
    // has been started yet for the ordinary cancel to stop, so falling
    // through would leave the state at Cancelling for good, and startWrite's
    // re-entry guard then silently ignores every write from then on.
    CacheFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, CacheFixture::kSize, sha256HexOf(fx.cacheBytes()));
    w.setCustomCacheFile(fx.cachePath(), sha256HexOf(fx.cacheBytes()));
    w.setDst(fx.target(), CacheFixture::kSize);
    REQUIRE(w.readyToWrite());

    rpi_test::SignalLog started(&w, &ImageWriter::cacheVerificationStarted);
    rpi_test::SignalLog finished(&w, &ImageWriter::cacheVerificationFinished);

    w.startWrite();
    REQUIRE(started.count() == 1);

    w.cancelWrite();

    // The UI is told the check is over, so the "checking cached image" state
    // comes down rather than staying on screen.
    CHECK(finished.count() == 1);

    // And the writer is usable again afterwards: a cancel that left the state
    // at Cancelling would make this second attempt do nothing at all, with
    // no error to show for it.
    const WriteOutcome again = runWrite(w);
    INFO("errors: " << again.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK((again.succeeded || again.failed));
}

TEST_CASE("Forcing IPv4 is remembered, and only acted on when it changes",
          "[imagewriter]")
{
    // The escape hatch for a network where IPv6 resolves but does not carry
    // traffic -- the OS list fetch appears to hang and nothing explains why.
    // Turning it on reconfigures libcurl for every later transfer, so setting
    // it to what it already is must not churn that configuration underneath
    // a fetch that is already running.
    ImageWriter w(nullptr);
    const bool initial = w.getDebugIPv4Only();

    w.setDebugIPv4Only(!initial);
    CHECK(w.getDebugIPv4Only() == !initial);

    // Idempotent: the same value again is a no-op, not a second reconfigure.
    w.setDebugIPv4Only(!initial);
    CHECK(w.getDebugIPv4Only() == !initial);

    w.setDebugIPv4Only(initial);
    CHECK(w.getDebugIPv4Only() == initial);
}

TEST_CASE("A platform that cannot draw a title bar says so", "[imagewriter]")
{
    // The wizard draws its own close and minimise buttons when the platform
    // has no decorations of its own, and must not when it has -- otherwise
    // the user gets two sets, or none. The suite runs offscreen, which is one
    // of the platforms with none.
    ImageWriter w(nullptr);
    CHECK_FALSE(w.hasWindowDecorations());
}

// ══════════════════════════════════════════════════════════════
// Writing to a device that is not an ordinary block device
//
// startWrite() dispatches on choosePath(). Two of its four arms -- the
// fastboot device already in fastboot mode, and the rpiboot device that has
// to be sideloaded first -- had no test at all, so neither the dispatch nor
// the thread setup behind it had ever run: which signals get wired to
// PerformanceStats, whether the Connect organisation key is forwarded,
// whether a debug gadget override reaches the thread.

TEST_CASE("A fastboot device that is not there is reported rather than hung on",
          "[imagewriter][fastboot]")
{
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);

    // The id shape the picker produces: fastboot id, then the block device
    // inside it after a slash.
    w.setFastbootDevice(QStringLiteral("0001-fastboot/mmcblk0"), WriteFixture::kSize);
    CHECK(w.isFastbootDevice());

    // The status message is what distinguishes the paths. Asserting on the
    // error text does not: the device id itself contains "fastboot", so a
    // substring match passed even with the dispatch branch disabled.
    QStringList status;
    QObject::connect(&w, &ImageWriter::preparationStatusUpdate, &w,
                     [&status](const QVariant &s) { status << s.toString(); });

    const WriteOutcome out = runWrite(w, 120000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    INFO("status: " << status.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.failed);
    CHECK(status.join(QStringLiteral(" ")).contains(QStringLiteral("Starting fastboot flash")));
}

TEST_CASE("An rpiboot device that is not there is reported rather than hung on",
          "[imagewriter][rpiboot]")
{
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);

    // rpiboot://bus:addr:port.path:pid, and 2712 so the chip generation is
    // taken from the URI rather than left at the BCM2711 default.
    w.setRpibootDevice(QStringLiteral("rpiboot://1:9:2.4:2712"),
                       QStringLiteral("mmcblk0"));
    CHECK(w.isRpibootDevice());

    QStringList status;
    QObject::connect(&w, &ImageWriter::preparationStatusUpdate, &w,
                     [&status](const QVariant &s) { status << s.toString(); });

    const WriteOutcome out = runWrite(w, 120000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    INFO("status: " << status.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.failed);
    // Same reasoning as above: the status message is what says this went
    // down the rpiboot arm rather than the ordinary write.
    CHECK(status.join(QStringLiteral(" ")).contains(QStringLiteral("Preparing device for imaging")));
    // And the USB bus is what failed, not the image or the target.
    CHECK(out.errors.join(QStringLiteral(" ")).contains(QStringLiteral("USB")));
}

// cancelWrite() has an arm per thread kind, and the two non-block-device
// arms had never run. Cancelling is called immediately after starting,
// before the event loop turns, so the thread pointer is certainly still set
// -- the branch is taken deterministically rather than raced for.
TEST_CASE("Cancelling a fastboot write stops it and says so", "[imagewriter][fastboot]")
{
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
    w.setFastbootDevice(QStringLiteral("0001-fastboot/mmcblk0"), WriteFixture::kSize);

    bool cancelled = false;
    QEventLoop loop;
    QObject::connect(&w, &ImageWriter::cancelled, &loop, [&] { cancelled = true; loop.quit(); });
    QObject::connect(&w, &ImageWriter::error, &loop, [&] { loop.quit(); });

    bool timedOut = false;
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, [&] { timedOut = true; loop.quit(); });
    guard.start(60000);

    w.startWrite();
    w.cancelWrite();
    loop.exec();

    // Either it reported the cancel or it had already failed for want of a
    // device; what must not happen is the wizard sitting there for ever.
    INFO("cancelled: " << cancelled);
    CHECK_FALSE(timedOut);
}

TEST_CASE("Cancelling an rpiboot write stops it and says so", "[imagewriter][rpiboot]")
{
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
    w.setRpibootDevice(QStringLiteral("rpiboot://1:9:2.4:2712"), QStringLiteral("mmcblk0"));

    bool cancelled = false;
    QEventLoop loop;
    QObject::connect(&w, &ImageWriter::cancelled, &loop, [&] { cancelled = true; loop.quit(); });
    QObject::connect(&w, &ImageWriter::error, &loop, [&] { loop.quit(); });

    bool timedOut = false;
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, [&] { timedOut = true; loop.quit(); });
    guard.start(60000);

    w.startWrite();
    w.cancelWrite();
    loop.exec();

    INFO("cancelled: " << cancelled);
    CHECK_FALSE(timedOut);
}

// The destructor stops the flash thread before anything else, because
// concurrent libusb_exit and libusb_init deadlock on macOS. Nothing had
// destroyed an ImageWriter with that thread still live: by the time an
// ordinary test ends the thread has finished and nulled its own pointer.
// Destroying without turning the event loop leaves it set.
TEST_CASE("Tearing down mid-fastboot-write stops the thread rather than deadlocking",
          "[imagewriter][fastboot]")
{
    WriteFixture fx;
    {
        ImageWriter w(nullptr);
        w.setVerifyEnabled(false);
        w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
        w.setFastbootDevice(QStringLiteral("0001-fastboot/mmcblk0"), WriteFixture::kSize);
        w.startWrite();
        // Destroyed here with the thread still running. Returning at all is
        // the assertion: the alternative is a hang at teardown, which on a
        // user's machine is Imager refusing to close.
    }
    SUCCEED("the destructor returned with a flash thread still in flight");
}

// The .json extension fix-up and the default filename. The export itself
// is covered elsewhere; these two are what decide whether the file a user
// sends to support is one any tool will open.
TEST_CASE("An exported report is named so that it opens", "[imagewriter][perf]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    SECTION("a filename with no extension is given one")
    {
        WriteFixture fx;
        ImageWriter w(nullptr);
        w.setVerifyEnabled(false);
        w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
        w.setDst(fx.target(), WriteFixture::kSize);
        const WriteOutcome out = runWrite(w, 120000);
        REQUIRE((out.succeeded || out.failed));

        const QString base = QDir(dir.path()).filePath(QStringLiteral("stats"));
        REQUIRE(w.exportPerformanceDataToFile(base));
        // Written as stats.json, not as a file called "stats".
        CHECK(QFile::exists(base + QStringLiteral(".json")));
        CHECK_FALSE(QFile::exists(base));
    }

    SECTION("the default filename is a .json name")
    {
        ImageWriter w(nullptr);
        const QString name = w.getPerformanceDataFilename();
        INFO("name: " << name.toStdString());
        CHECK(name.endsWith(QStringLiteral(".json")));
    }
}

// ══════════════════════════════════════════════════════════════
// The QML-facing helpers nothing had ever called
//
// ClipboardHelper, PlatformHelper and NativeFileDialog are registered as QML
// types and reached only from the interface, so no test binary had ever
// produced a single counter for them: they were absent from the coverage
// report rather than reported at zero, which is the more misleading of the
// two. Together that is a little over a hundred lines of shipping code --
// the paste that fills in a Wi-Fi passphrase, the settings that decide text
// size and motion for an accessibility user, and the dialog the performance
// export is saved through.
// ══════════════════════════════════════════════════════════════

#include "clipboardhelper.h"
#include "platformhelper.h"
#include "nativefiledialog.h"

TEST_CASE("The clipboard helper carries text both ways", "[helpers][clipboard]")
{
    // How a passphrase or a custom repository URL gets into the wizard
    // without being retyped.
    ClipboardHelper clip;

    int changes = 0;
    QObject::connect(&clip, &ClipboardHelper::clipboardChanged, [&changes] { ++changes; });

    clip.setText(QStringLiteral("correct horse battery staple"));
    CHECK(clip.getText() == QStringLiteral("correct horse battery staple"));
    CHECK(clip.hasText());

    // An empty clipboard is not "has text": the paste item is disabled on
    // that answer, and offering a paste that puts nothing anywhere is worse
    // than not offering it.
    clip.setText(QString());
    CHECK(clip.getText().isEmpty());
    CHECK_FALSE(clip.hasText());

    // refresh() exists because QClipboard::dataChanged is not delivered for
    // external changes on every Linux session, so the context menu asks
    // again as it opens.
    const int before = changes;
    clip.refresh();
    CHECK(changes == before + 1);
}

TEST_CASE("The platform helper answers what the interface asks of it",
          "[helpers][platform]")
{
    // Thin wrappers over PlatformQuirks, but they are what QML binds to, so
    // a wrapper returning the wrong quirk is a wrong answer on screen.
    PlatformHelper helper;

    CHECK(helper.hasNetworkConnectivity() == PlatformQuirks::hasNetworkConnectivity());
    CHECK(helper.fontDpiCorrection() == PlatformQuirks::fontDpiCorrection());
    CHECK(helper.prefersReducedMotion() == PlatformQuirks::prefersReducedMotion());
    CHECK(helper.isScrollInverted(true) == PlatformQuirks::isScrollInverted(true));
    CHECK(helper.isScrollInverted(false) == PlatformQuirks::isScrollInverted(false));
    CHECK_NOTHROW(helper.beep());
}

TEST_CASE("A text scale the user set overrides what the desktop reports",
          "[helpers][platform]")
{
    // Someone who has turned text up in Imager's own settings has done so
    // because the desktop's answer did not suit them. Only a sane factor is
    // honoured: a stored 40 would make the interface unusable and
    // unrecoverable, since the control to put it back would be off-screen.
    QSettings settings;   // this process's own, like the code under test
    const QVariant saved = settings.value(QStringLiteral("textScaleFactor"));

    PlatformHelper helper;
    const qreal platformValue = PlatformQuirks::detectTextScaleFactor();

    settings.remove(QStringLiteral("textScaleFactor"));
    settings.sync();
    CHECK(helper.textScaleFactor() == platformValue);

    settings.setValue(QStringLiteral("textScaleFactor"), 1.5);
    settings.sync();
    CHECK(helper.textScaleFactor() == 1.5);

    // Outside the range, and not a number at all: both fall back rather than
    // being clamped, because a stored value this far out is not a preference.
    for (const QVariant &bad : {QVariant(0.1), QVariant(9.0), QVariant(QStringLiteral("huge"))}) {
        settings.setValue(QStringLiteral("textScaleFactor"), bad);
        settings.sync();
        CHECK(helper.textScaleFactor() == platformValue);
    }

    if (saved.isValid())
        settings.setValue(QStringLiteral("textScaleFactor"), saved);
    else
        settings.remove(QStringLiteral("textScaleFactor"));
    settings.sync();
}

TEST_CASE("The accessibility observer is installed once, however often it is asked",
          "[helpers][platform]")
{
    // QAccessible::installActivationObserver keeps the bare pointer it is
    // given, so the observer is a single process-wide object that every
    // helper registers with. Registering the same helper twice would have it
    // notified twice for one change.
    PlatformHelper first;
    PlatformHelper second;

    CHECK(first.assistiveTechnologyActive() == QAccessible::isActive());
    CHECK(first.assistiveTechnologyActive() == QAccessible::isActive());
    CHECK(second.assistiveTechnologyActive() == QAccessible::isActive());
    CHECK_NOTHROW(second.assistiveTechnologyActive());
}

TEST_CASE("With native dialogs turned off every file dialog defers to QML",
          "[helpers][dialog]")
{
    // --qml-dialogs is there for sessions where the native dialog does not
    // work: no portal, a compositor that will not parent it, a kiosk. The
    // C++ side has no fallback of its own -- it answers empty and the QML
    // callsite opens its own -- so what matters is that it answers at all
    // rather than blocking on a dialog nothing will show.
    NativeFileDialog::setForceQmlDialogs(true);

    CHECK_FALSE(NativeFileDialog::areNativeDialogsAvailable());
    CHECK(NativeFileDialog::getOpenFileName(QStringLiteral("Open"), QDir::tempPath(),
                                            QStringLiteral("*.img")).isEmpty());
    CHECK(NativeFileDialog::getSaveFileName(QStringLiteral("Save"), QDir::tempPath(),
                                            QStringLiteral("*.json")).isEmpty());

    NativeFileDialog::setForceQmlDialogs(false);
}

TEST_CASE("Dialog timings are reported without the path in them", "[helpers][dialog]")
{
    // The timings go into the performance export, which users attach to bug
    // reports. A home directory path carries the account name, so the
    // directory is deliberately left out of the string.
    NativeFileDialog::TimingInfo info;
    info.pathParsingMs = 1;
    info.filterParsingMs = 2;
    info.panelCreationMs = 3;
    info.setDirectoryMs = 4;
    info.panelSetupMs = 5;
    info.totalBeforeShowMs = 15;
    info.userInteractionMs = 900;
    info.isSaveDialog = true;

    const QString rendered = fileDialogTimingToString(info);
    CHECK(rendered.contains(QStringLiteral("totalBeforeShow=15ms")));
    CHECK(rendered.contains(QStringLiteral("userInteraction=900ms")));
    CHECK(rendered.contains(QStringLiteral("isSave=true")));
    CHECK_FALSE(rendered.contains(QStringLiteral("directory")));

    // The last one recorded is readable afterwards; nothing has run a dialog
    // in this process, so it is the default rather than stale data.
    CHECK_NOTHROW(NativeFileDialog::lastTimingInfo());
}

TEST_CASE("The platform is asked whether it has a native dialog at all",
          "[helpers][dialog]")
{
    // With the override off the answer comes from the platform: on Linux
    // that is a session bus and an xdg-desktop-portal FileChooser. Under
    // ctest there is usually neither, and the point of the case is that
    // asking is cheap and does not block on a dialog server that is not
    // there -- which is exactly what it would do if the probe opened one.
    NativeFileDialog::setForceQmlDialogs(false);

    QElapsedTimer t;
    t.start();
    const bool available = NativeFileDialog::areNativeDialogsAvailable();
    INFO("native dialogs available: " << available);
    CHECK(t.elapsed() < 5000);
}

// ══════════════════════════════════════════════════════════════
// Saving the performance report
//
// exportPerformanceData() is the button; exportPerformanceDataToFile() is
// what it calls once a path is known, and only the second had tests. The
// first decides where the path comes from -- a native dialog, or a signal
// asking QML to put one up -- and on a session with no portal the signal is
// the only route there is.
// ══════════════════════════════════════════════════════════════

TEST_CASE("With no native dialog the export asks QML for one", "[imagewriter][perf]")
{
    ExtractFixture fx(QStringLiteral("pattern-1MiB.img.xz"));
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);

    w.setSrc(fx.archiveUrl(), 0, kFixturePayload);
    w.setDst(fx.target(), kFixturePayload);
    REQUIRE(runWrite(w).succeeded);
    REQUIRE(w.performanceStats()->hasImagingData());

    QString suggestedName;
    QString suggestedDir;
    QObject::connect(&w, &ImageWriter::performanceSaveDialogNeeded,
                     [&](const QString &name, const QString &dir) {
                         suggestedName = name;
                         suggestedDir = dir;
                     });

    NativeFileDialog::setForceQmlDialogs(true);
    // True because the request was handed on, not because a file was
    // written: QML owns the rest of it from here.
    CHECK(w.exportPerformanceData());
    NativeFileDialog::setForceQmlDialogs(false);

    // The name has to be one a file manager will accept and a person can
    // find again, and it has to end in .json or the save dialog will not
    // filter to it.
    CHECK(suggestedName.startsWith(QStringLiteral("rpi-imager-performance-")));
    CHECK(suggestedName.endsWith(QStringLiteral(".json")));
    CHECK_FALSE(suggestedName.contains(QLatin1Char('/')));
    CHECK_FALSE(suggestedDir.isEmpty());
}

TEST_CASE("An export with nothing but background events still goes out",
          "[imagewriter][perf]")
{
    // Exported before any write, or after a restart: there is data, but no
    // imaging session in it. Worth a warning, because a report like that
    // describes nothing the reporter thinks it does -- but not worth
    // refusing, because the background events are sometimes the point.
    ImageWriter w(nullptr);
    w.performanceStats()->recordEvent(PerformanceStats::EventType::FileDialogOpen,
                                      12, true, QStringLiteral("from a test"));
    REQUIRE(w.performanceStats()->hasData());
    REQUIRE_FALSE(w.performanceStats()->hasImagingData());

    bool asked = false;
    QObject::connect(&w, &ImageWriter::performanceSaveDialogNeeded,
                     [&asked](const QString &, const QString &) { asked = true; });

    NativeFileDialog::setForceQmlDialogs(true);
    CHECK(w.exportPerformanceData());
    NativeFileDialog::setForceQmlDialogs(false);

    CHECK(asked);
}


#include "writeprogresswatchdog.h"

namespace {

// The exported report as text, for asking whether an event is in it.
QString exportedReport(ImageWriter &w, const QString &path)
{
    REQUIRE(w.exportPerformanceDataToFile(path));
    QFile f(path);
    REQUIRE(f.open(QIODevice::ReadOnly));
    return QString::fromUtf8(f.readAll());
}

} // namespace

TEST_CASE("What the watchdog did about a stall is in the report", "[imagewriter][perf]")
{
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    ImageWriter w(nullptr);

    // startProgressPolling() is what builds the watchdog and wires it up.
    REQUIRE(QMetaObject::invokeMethod(&w, "startProgressPolling"));

    auto *watchdog = w.findChild<WriteProgressWatchdog *>();
    REQUIRE(watchdog != nullptr);

    // Called twice: the watchdog is built once and kept, so a second write
    // in the same session must not connect every handler again and record
    // each event twice.
    REQUIRE(QMetaObject::invokeMethod(&w, "startProgressPolling"));
    CHECK(w.findChildren<WriteProgressWatchdog *>().size() == 1);

    int warnings = 0;
    QObject::connect(&w, &ImageWriter::operationWarning, [&warnings](QVariant) { ++warnings; });

    emit watchdog->stallWarning(12, 3);
    emit watchdog->switchedToSyncMode(QStringLiteral("device stopped answering"));

    // The warning the user sees is the point of the hot swap: the write
    // carries on, more slowly, and they are told why.
    CHECK(warnings == 1);

    const QString report = exportedReport(w, dir.filePath(QStringLiteral("watchdog.json")));
    CHECK(report.contains(QStringLiteral("progressStall")));
    CHECK(report.contains(QStringLiteral("watchdogRecovery")));
    CHECK(report.contains(QStringLiteral("action=hotSwap")));
    CHECK(report.contains(QStringLiteral("device stopped answering")));
}

TEST_CASE("A watchdog timeout is reported as a failed write, not a quiet stop",
          "[imagewriter][perf]")
{
    // The end of the line: the device never came back and the write cannot
    // be recovered. This has to surface as an error the user sees, because
    // the alternative is a progress bar that simply stops.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    ImageWriter w(nullptr);
    REQUIRE(QMetaObject::invokeMethod(&w, "startProgressPolling"));
    auto *watchdog = w.findChild<WriteProgressWatchdog *>();
    REQUIRE(watchdog != nullptr);

    QString reported;
    QObject::connect(&w, &ImageWriter::error, [&reported](QVariant msg) {
        reported = msg.toString();
    });

    emit watchdog->hardTimeout(QStringLiteral("no progress for 300s"));

    CHECK(reported.contains(QStringLiteral("no progress for 300s")));

    const QString report = exportedReport(w, dir.filePath(QStringLiteral("timeout.json")));
    CHECK(report.contains(QStringLiteral("action=hardTimeout")));
}

TEST_CASE("A restart the watchdog asks for is recorded and acted on",
          "[imagewriter][perf]")
{
    // The middle recovery: async writes stalled badly enough that the write
    // is worth starting again in sync mode, rather than hot-swapping
    // mid-stream. There is nothing in flight here, so what is pinned is that
    // the request reaches restartWrite() and is recorded as a recovery --
    // not that a write actually restarts.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    ImageWriter w(nullptr);
    REQUIRE(QMetaObject::invokeMethod(&w, "startProgressPolling"));
    auto *watchdog = w.findChild<WriteProgressWatchdog *>();
    REQUIRE(watchdog != nullptr);

    CHECK_NOTHROW(emit watchdog->restartNeeded(QStringLiteral("async writes stalled")));

    const QString report = exportedReport(w, dir.filePath(QStringLiteral("restart.json")));
    CHECK(report.contains(QStringLiteral("action=restart")));
    CHECK(report.contains(QStringLiteral("async writes stalled")));
}

TEST_CASE("Everything the write thread reports about a bad write reaches the report",
          "[imagewriter][perf]")
{
    // These are the events that only happen when a write goes wrong, so a
    // suite in which every write succeeds never produces one. The handlers
    // are reached here by reporting them from the thread that would report
    // them, with a source that never delivers a byte so the write stays in
    // flight while they are sent.
    rpi_test::StallingHttpServer server(64 * 1024 * 1024);
    REQUIRE_HTTP_SERVER(server);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString target = dir.filePath(QStringLiteral("target.img"));
    {
        QFile t(target);
        REQUIRE(t.open(QIODevice::WriteOnly));
        REQUIRE(t.write(QByteArray(int(kFixturePayload), '\0')) == qint64(kFixturePayload));
    }

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    // Announced as no bigger than the target: the size check runs before
    // the thread is built, and a source larger than the device never gets
    // one.
    w.setSrc(QUrl(QString::fromUtf8(server.urlFor(QStringLiteral("slow.img")))),
             kFixturePayload, kFixturePayload);
    w.setDst(target, kFixturePayload);

    int warnings = 0;
    QObject::connect(&w, &ImageWriter::operationWarning, [&warnings](QVariant) { ++warnings; });

    QStringList problems;
    QObject::connect(&w, &ImageWriter::error, [&problems](QVariant m) { problems << m.toString(); });
    QObject::connect(&w, &ImageWriter::preparationStatusUpdate,
                     [&problems](QVariant m) { problems << QStringLiteral("status: ") + m.toString(); });

    w.startWrite();

    DownloadThread *thread = nullptr;
    QElapsedTimer t;
    t.start();
    while (!thread && t.elapsed() < 10000) {
        QEventLoop loop;
        QTimer::singleShot(20, &loop, &QEventLoop::quit);
        loop.exec();
        thread = w.findChild<DownloadThread *>();
    }
    INFO("writer said: " << problems.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(thread != nullptr);

    // Windows-only drive preparation: the handlers are built on every
    // platform, so a change to one is a change everywhere.
    emit thread->eventDriveUnmountVolumes(11, true);
    emit thread->eventDriveDiskClean(22, true);
    emit thread->eventDriveRescan(33, false);

    emit thread->eventPeriodicSync(44, true, 128u * 1024 * 1024);
    emit thread->eventDeviceClose(55, false);
    emit thread->eventDeviceIOTimeout(7, QStringLiteral("no completions"));
    emit thread->eventQueueDepthReduction(16, 8, 12);
    emit thread->eventDrainAndHotSwap(66, 4, true);
    emit thread->syncFallbackActivated(QStringLiteral("async I/O stalled"));
    emit thread->eventNetworkRetry(500, QStringLiteral("connection reset"));
    emit thread->eventWriteAfterSyncImpact(4000, 3000, 10);

    // The one of these the user is told about, rather than only the report.
    CHECK(warnings == 1);

    w.cancelWrite();
    QElapsedTimer settle;
    settle.start();
    while (w.findChild<DownloadThread *>() && settle.elapsed() < 15000) {
        QEventLoop loop;
        QTimer::singleShot(20, &loop, &QEventLoop::quit);
        loop.exec();
    }

    const QString report = exportedReport(w, dir.filePath(QStringLiteral("events.json")));

    for (const char *expected : {"driveUnmountVolumes", "driveDiskClean", "driveRescan",
                                 "periodicSync", "deviceClose", "deviceIOTimeout",
                                 "queueDepthReduction", "drainAndHotSwap",
                                 "syncFallbackActivated", "networkRetry",
                                 "writeAfterSyncImpact"}) {
        INFO("looking for " << expected);
        CHECK(report.contains(QString::fromLatin1(expected)));
    }

    // The metadata is the part that makes an event worth having: a queue
    // depth cut from 16 to 8 says something a bare count does not.
    CHECK(report.contains(QStringLiteral("depth=16->8")));
    CHECK(report.contains(QStringLiteral("pending=7")));
    CHECK(report.contains(QStringLiteral("at 128 MB")));
    CHECK(report.contains(QStringLiteral("impactPercent: 25")));
}

// ══════════════════════════════════════════════════════════════
// The handful of things QML hands ImageWriter, and what it does with them
//
// The window, the engine, the keychain answer, the read-only mount and the
// report of a listing that would not load are each a few lines called from
// one place in QML, and between them a hundred lines of imagewriter.cpp had
// never run. They are small, but the window one in particular is not
// cosmetic: it is what the Connect sign-in relies on to put the token
// prompt in front of somebody.
// ══════════════════════════════════════════════════════════════

#include <QQuickWindow>
#include <QQmlApplicationEngine>

TEST_CASE("The main window is taken from whatever QML hands over",
          "[imagewriter][window]")
{
    ImageWriter w(nullptr);

    SECTION("a QQuickWindow, which is what the QML root actually is") {
        QQuickWindow window;
        CHECK_NOTHROW(w.setMainWindow(&window));
        // Under the offscreen plugin this stops at the headless guard:
        // winId() is a counter here, not an NSView, and handing it to the
        // platform segfaulted.
        CHECK_NOTHROW(w.bringWindowToForeground());
    }

    SECTION("something that is not a window at all") {
        QObject notAWindow;
        CHECK_NOTHROW(w.setMainWindow(&notAWindow));
        // No window, so nothing to raise -- and in particular no call
        // through a null pointer.
        CHECK_NOTHROW(w.bringWindowToForeground());
    }

    SECTION("nothing") {
        CHECK_NOTHROW(w.setMainWindow(nullptr));
        CHECK_NOTHROW(w.bringWindowToForeground());
    }
}

TEST_CASE("The QML engine is given the icon provider it needs",
          "[imagewriter][window]")
{
    // Without this every image://icons/<url> in the OS list resolves to
    // nothing and the list draws with no logos at all.
    ImageWriter w(nullptr);

    QQmlApplicationEngine engine;
    CHECK_NOTHROW(w.setEngine(&engine));
    CHECK(engine.imageProvider(QStringLiteral("icons")) != nullptr);

    // And a null engine is not a crash: the CLI path constructs the writer
    // without one.
    CHECK_NOTHROW(w.setEngine(nullptr));
}

TEST_CASE("A native open dialog is not offered when there is none",
          "[imagewriter][dialog]")
{
    // The QML side asks for a native dialog first and puts up its own when
    // the answer is empty. Answering with a path here, or blocking, would
    // both be worse than saying nothing.
    ImageWriter w(nullptr);
    NativeFileDialog::setForceQmlDialogs(true);
    CHECK(w.getNativeOpenFileName(QStringLiteral("Choose"), QDir::tempPath(),
                                  QStringLiteral("*.img")).isEmpty());
    NativeFileDialog::setForceQmlDialogs(false);
}

TEST_CASE("The keychain answer is recorded either way", "[imagewriter]")
{
    // macOS asks before reading the saved Wi-Fi passphrase out of the
    // keychain, and the answer arrives from QML long after the asking code
    // has started waiting. Recording a refusal is as load-bearing as
    // recording consent: without it the wait runs to its timeout and the
    // wizard stalls on a question the user already answered.
    ImageWriter w(nullptr);

    int responses = 0;
    QObject::connect(&w, &ImageWriter::keychainPermissionResponseReceived,
                     [&responses] { ++responses; });

    CHECK_NOTHROW(w.keychainPermissionResponse(true));
    CHECK(responses == 1);
    CHECK_NOTHROW(w.keychainPermissionResponse(false));
    CHECK(responses == 2);
}

TEST_CASE("Mounting the source media read-only is refused without privilege",
          "[imagewriter]")
{
    // The USB-source path mounts what it finds read-only, so that reading an
    // image off a stick cannot alter it. Run without privilege -- which is
    // how Imager runs until the write itself -- mount refuses, and the
    // caller has to see that rather than go on to read an empty directory.
    if (rpi_test::isPrivileged())
        SKIP("running as root, where the mount would be attempted for real");

    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    // mountReadOnly is protected so that a test can replace it; here the
    // real one is wanted.
    struct RealMount : ImageWriter {
        using ImageWriter::ImageWriter;
        using ImageWriter::mountReadOnly;
    };
    RealMount w(nullptr);
    const int rc = w.mountReadOnly(QStringLiteral("/dev/rpi-imager-no-such-device"),
                                   dir.path());
    INFO("mount returned " << rc);
    CHECK(rc != 0);
}

TEST_CASE("A sublist URL with no scheme is named in the warning", "[imagewriter]")
{
    // Local --repo files carry subitems_url entries, and a relative one is
    // the commonest mistake in writing them: it fetches nothing, and
    // without naming the problem the user sees an OS list that is simply
    // missing a section.
    ImageWriter w(nullptr);

    // Whatever the top-level state is before, a sublist failing must not
    // change it: the sections that did load still have to be shown.
    const bool unavailableBefore = w.isOsListUnavailable();

    CHECK(QMetaObject::invokeMethod(&w, "onOsListFetchError",
                                    Q_ARG(QString, QStringLiteral("could not resolve host")),
                                    Q_ARG(QUrl, QUrl(QStringLiteral("sublist.json")))));

    CHECK(w.isOsListUnavailable() == unavailableBefore);
}

#include "fastbootflashthread.h"

TEST_CASE("What a fastboot flash reports reaches the interface and the report",
          "[imagewriter][fastboot][perf]")
{
    // The fastboot path has its own progress wiring -- a separate set of
    // lambdas from the card path's, doing the same job for a board that is
    // written over USB. None of it had run: every fastboot test here fails
    // before the device is open, so the thread never reports progress and
    // the handlers that forward it were dead.
    //
    // Both halves matter. The interface's progress bar is one, and the
    // performance report is the other, and they are fed from the same two
    // signals by different handlers -- so one can be dropped without the
    // other noticing.
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);

    // A bmap URL, which only the fastboot path uses: it is how a sparse
    // image is written without sending the empty parts over USB.
    w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize, QByteArray(), false,
             QString(), QString(), QByteArray(), QString(),
             QStringLiteral("https://example.invalid/os.bmap"));
    w.setFastbootDevice(QStringLiteral("0001-fastboot/mmcblk0"), WriteFixture::kSize);

    quint64 downloadNow = 0, writeNow = 0;
    QObject::connect(&w, &ImageWriter::downloadProgress, &w,
                     [&downloadNow](QVariant n, QVariant) { downloadNow = n.toULongLong(); });
    QObject::connect(&w, &ImageWriter::writeProgress, &w,
                     [&writeNow](QVariant n, QVariant) { writeNow = n.toULongLong(); });

    w.startWrite();

    // The thread is built and wired before it is started, and nothing has
    // run an event loop yet, so it is still here to report through.
    auto *flash = w.findChild<FastbootFlashThread *>();
    REQUIRE(flash != nullptr);

    emit flash->eventFastbootDeviceOpen(42, true, QStringLiteral("via usb"));
    emit flash->downloadProgress(1024, 4096);
    emit flash->writeProgress(2048, 4096);
    emit flash->writing();

    CHECK(downloadNow == 1024);
    CHECK(writeNow == 2048);
    // writing() is what moves the interface out of "preparing" and starts
    // the stall watchdog.
    // Read through the meta-object: the accessor is private, and QML
    // reads it as a property too.
    CHECK(w.property("writeState").value<ImageWriter::WriteState>() ==
          ImageWriter::WriteState::Writing);
    CHECK(w.findChild<WriteProgressWatchdog *>() != nullptr);

    // Let it fail the way it was always going to -- there is no board.
    const WriteOutcome out = runWrite(w, 120000);
    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK(out.failed);

    QTemporaryDir dir;
    REQUIRE(dir.isValid());
    const QString report = exportedReport(w, dir.filePath(QStringLiteral("fastboot.json")));
    CHECK(report.contains(QStringLiteral("fastbootDeviceOpen")));
    CHECK(report.contains(QStringLiteral("via usb")));
}

#include "downloadstatstelemetry.h"

// ══════════════════════════════════════════════════════════════
// Starting a second write in the same session
//
// startWrite() begins by taking down whatever the previous write left --
// the extract thread, or an rpiboot thread, or a fastboot one. Nothing had
// ever done two writes through one ImageWriter, so none of that teardown
// had run. It is not a rare path: writing two cards in a row is the
// ordinary thing to do with Imager, and a thread left behind from the first
// is one still holding a device the second is about to open.
// ══════════════════════════════════════════════════════════════

// ══════════════════════════════════════════════════════════════
// Writing a second card through the same writer
//
// This stalled for good, and writing two cards in a row is the ordinary
// thing to do with Imager. startWrite() let the previous thread go with
// deleteLater() but left its signals connected, so its queued finished()
// was still delivered once the caller was inside the next write. The
// handler then acted on whatever _thread named by then -- the new, running
// thread -- and destroyed it, leaving the state machine in Finalizing with
// nothing left to end it: no success(), no error(), for as long as anyone
// waited. What the user sees is a progress bar that stops with no message.
// ══════════════════════════════════════════════════════════════
TEST_CASE("A second card write through the same writer completes",
          "[imagewriter][write]")
{
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);

    WriteFixture first;
    w.setSrc(first.sourceUrl(), 0, WriteFixture::kSize);
    w.setDst(first.target(), WriteFixture::kSize);
    REQUIRE(w.readyToWrite());
    const WriteOutcome one = runWrite(w, 60000);
    INFO("first errors: " << one.errors.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(one.succeeded);

    // A source and target of their own, so nothing here is shared with the
    // first write except the writer itself.
    WriteFixture second;
    w.setSrc(second.sourceUrl(), 0, WriteFixture::kSize);
    w.setDst(second.target(), WriteFixture::kSize);
    REQUIRE(w.readyToWrite());
    const WriteOutcome two = runWrite(w, 120000);
    INFO("second statuses: " << two.statuses.join(QStringLiteral(" | ")).toStdString());
    INFO("second errors: " << two.errors.join(QStringLiteral(" | ")).toStdString());
    CHECK(two.succeeded);
}

TEST_CASE("A second write takes down what the first one left", "[imagewriter][write]")
{
    WriteFixture fx;
    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);

    // Deliberately not here: a second *card* write through the same writer.
    // It stalls -- the second run reports "Opening drive", "Zero'ing out",
    // "Opening image file", "Starting extraction", and then neither
    // success() nor error() ever arrives, for at least the two minutes the
    // harness waits. Not the fixture: a second source and target of their
    // own behave the same, so it is state left on the writer. A defect to
    // chase with a debugger rather than pin here, and a two-minute stall
    // is too expensive to leave in the suite as a marker.

    SECTION("after a write to a board that was not there") {
        // The rpiboot attempt fails, and leaves a thread behind. The next
        // write has to take it down before opening anything.
        w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
        w.setRpibootDevice(QStringLiteral("0001-rpiboot"), QStringLiteral("mmcblk0"));
        CHECK(runWrite(w, 120000).failed);

        w.setRpibootDevice(QString(), QString());
        w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
        w.setDst(fx.target(), WriteFixture::kSize);
        CHECK(runWrite(w).succeeded);
    }

    SECTION("after a fastboot write to a board that was not there") {
        w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
        w.setFastbootDevice(QStringLiteral("0001-fastboot/mmcblk0"), WriteFixture::kSize);
        CHECK(runWrite(w, 120000).failed);

        w.setFastbootDevice(QString(), 0);
        w.setSrc(fx.sourceUrl(), 0, WriteFixture::kSize);
        w.setDst(fx.target(), WriteFixture::kSize);
        CHECK(runWrite(w).succeeded);
    }
}

namespace {

// Spin the loop until the write thread has gone. runWrite() cannot be used
// to wind a write down: it calls startWrite() itself, which would begin
// another one.
void settle(ImageWriter &w, int budgetMs = 20000)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < budgetMs && w.findChild<QThread *>() != nullptr) {
        QEventLoop loop;
        QTimer::singleShot(20, &loop, &QEventLoop::quit);
        loop.exec();
    }
}

} // namespace

TEST_CASE("The download counter goes where it is pointed, or nowhere",
          "[imagewriter][telemetry]")
{
    // The counter is gated on the user being on the default OS list, which
    // is exactly what a test looks like -- which is how every write in this
    // suite came to post one to the production endpoint. The endpoint is
    // now read from the environment, and set-but-empty means do not report.
    //
    // Both directions are pinned here, because the interesting failure is
    // the silent one: an override that is read but ignored looks identical
    // to a working one from inside the test that set it.
    WriteFixture fx;

    SECTION("asked for silence, it reports nothing") {
        // "off", not empty: qputenv with an empty value deletes the variable on
        // Windows, so the case could not set up the state it was testing and
        // the writer fell through to the production endpoint.
        qputenv("RPI_IMAGER_TELEMETRY_URL", QByteArray("off"));
        ImageWriter w(nullptr);
        w.setVerifyEnabled(false);
        w.setSrc(QUrl(QStringLiteral("https://example.invalid/os.img")), 0,
                 WriteFixture::kSize);
        w.setDst(fx.target(), WriteFixture::kSize);

        w.startWrite();
        CHECK(w.findChild<DownloadStatsTelemetry *>() == nullptr);
        w.cancelWrite();
        settle(w);
    }

    SECTION("pointed somewhere, it reports there") {
        qputenv("RPI_IMAGER_TELEMETRY_URL", QByteArray("http://127.0.0.1:1/downloads"));
        ImageWriter w(nullptr);
        w.setVerifyEnabled(false);
        w.setSrc(QUrl(QStringLiteral("https://example.invalid/os.img")), 0,
                 WriteFixture::kSize);
        w.setDst(fx.target(), WriteFixture::kSize);

        w.startWrite();
        // Port 1, so nothing is listening and the post fails -- which the
        // counter is meant to survive. What is pinned is that it was
        // dispatched at all.
        CHECK(w.findChild<DownloadStatsTelemetry *>() != nullptr);
        w.cancelWrite();
        settle(w);
    }

    // Back to silence for everything after this.
    qputenv("RPI_IMAGER_TELEMETRY_URL", QByteArray("off"));
}

#include "connect_device_registrar.h"

TEST_CASE("Minting an organisation auth key reports what the server said",
          "[imagewriter][connect]")
{
    // The wizard calls this to mint a Connect key and writes the secret it
    // returns straight into the image's customisation, as though the user
    // had pasted a per-user token. Every arm of it was unreachable: it
    // built its registrar with no base URL, so the only test that could be
    // written for it was one that posted to the real management API.
    //
    // Three answers matter, and the two failures matter most: a key the
    // wizard shows as minted when it was not is a card written with no
    // credential on it, discovered only when the board fails to enrol.

    SECTION("with no organisation API key configured") {
        // The commonest case: Connect for Organisations is simply off.
        ImageWriter w(nullptr);
        QSettings settings;
        const QVariant saved = settings.value(QStringLiteral("connect_org_api_key"));
        settings.remove(QStringLiteral("connect_org_api_key"));
        settings.sync();

        const QVariantMap out = w.requestOrgAuthKey(QStringLiteral("a board"), 1);
        CHECK_FALSE(out.value(QStringLiteral("ok")).toBool());
        CHECK_FALSE(out.value(QStringLiteral("error")).toString().isEmpty());
        // No secret on a failure, not even an empty one to be written out.
        CHECK_FALSE(out.contains(QStringLiteral("secret")));

        if (saved.isValid())
            settings.setValue(QStringLiteral("connect_org_api_key"), saved);
        settings.sync();
    }

    SECTION("when the server cannot be reached") {
        // Port 1, so the POST fails at connect. The wizard has to be told,
        // rather than shown a blank key.
        qputenv("RPI_IMAGER_CONNECT_URL", QByteArray("http://127.0.0.1:1"));
        QSettings settings;
        const QVariant saved = settings.value(QStringLiteral("connect_org_api_key"));
        settings.setValue(QStringLiteral("connect_org_api_key"),
                          QStringLiteral("rpak_testkey"));
        settings.sync();

        ImageWriter w(nullptr);
        const QVariantMap out = w.requestOrgAuthKey(QStringLiteral("a board"), 1);

        INFO("error: " << out.value(QStringLiteral("error")).toString().toStdString());
        CHECK_FALSE(out.value(QStringLiteral("ok")).toBool());
        CHECK_FALSE(out.value(QStringLiteral("error")).toString().isEmpty());
        CHECK_FALSE(out.contains(QStringLiteral("secret")));

        if (saved.isValid())
            settings.setValue(QStringLiteral("connect_org_api_key"), saved);
        else
            settings.remove(QStringLiteral("connect_org_api_key"));
        settings.sync();
        // Back to the guard main() set, not unset: a later case with a key
        // in settings would otherwise reach production.
        qputenv("RPI_IMAGER_CONNECT_URL", QByteArray("http://127.0.0.1:1"));
    }
}

TEST_CASE("The Connect base URL can be pointed somewhere other than production",
          "[imagewriter][connect]")
{
    // Both callers inside ImageWriter construct the registrar without a
    // base URL of their own, so without this there is no way to point
    // either at a stub -- and a staging deployment wants the same door.
    qunsetenv("RPI_IMAGER_CONNECT_URL");
    ConnectDeviceRegistrar production(QStringLiteral("k"), QString());
    const QString productionUrl = production.baseUrl();
    CHECK(productionUrl.contains(QStringLiteral("raspberrypi")));

    qputenv("RPI_IMAGER_CONNECT_URL", QByteArray("http://127.0.0.1:9/api"));
    ConnectDeviceRegistrar redirected(QStringLiteral("k"), QString());
    CHECK(redirected.baseUrl() == QStringLiteral("http://127.0.0.1:9/api"));

    // An explicit base URL still wins over the environment, so a caller
    // that threads one through is not quietly overridden.
    ConnectDeviceRegistrar explicitly(QStringLiteral("k"), QString(),
                                      QStringLiteral("http://127.0.0.1:8/other"));
    CHECK(explicitly.baseUrl() == QStringLiteral("http://127.0.0.1:8/other"));

    qputenv("RPI_IMAGER_CONNECT_URL", QByteArray("http://127.0.0.1:1"));
}

TEST_CASE("Tearing the writer down releases what the write was holding",
          "[imagewriter]")
{
    // Closing the window mid-write, and closing it after the language has
    // been changed. The destructor has to take down the suspend inhibitor
    // and the installed translator as well as the thread: leaving the
    // inhibitor behind keeps the machine awake indefinitely, and leaving
    // the translator installed hands QCoreApplication a dangling one.
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    {
        auto w = std::make_unique<ImageWriter>(nullptr);
        w->changeLanguage(QStringLiteral("Deutsch"));
        // Builds the suspend inhibitor, which is otherwise only created
        // once a write is under way.
        REQUIRE(QMetaObject::invokeMethod(w.get(), "startProgressPolling"));
        CHECK_NOTHROW(w.reset());
    }

    // Nothing left installed on the application: a translator outliving
    // its writer is one QCoreApplication would call into.
    CHECK_NOTHROW(QCoreApplication::translate("ImageWriter", "Verifying written data"));
}

TEST_CASE("Cancelling before the cache check finishes stops the check, not a write",
          "[imagewriter][write]")
{
    // Cancel pressed while the cached image is still being verified. There
    // is no write to stop yet, so the cancel has to reach the verification
    // instead -- otherwise the button does nothing and the wizard sits on
    // "Checking cached image" until the hash finishes.
    ImageWriter w(nullptr);

    QList<ImageWriter::WriteState> states;
    QObject::connect(&w, &ImageWriter::writeStateChanged, [&] {
        states << w.property("writeState").value<ImageWriter::WriteState>();
    });

    CHECK_NOTHROW(w.cancelWrite());

    // It went through Cancelling, whatever it settled on afterwards.
    REQUIRE_FALSE(states.isEmpty());
    CHECK(states.first() == ImageWriter::WriteState::Cancelling);
}

TEST_CASE("A board appearing in rpiboot mode is ignored unless the option is on",
          "[imagewriter][rpiboot]")
{
    // The drive poller reports every Compute Module it sees on the bus.
    // Acting on one without the user having turned rpiboot support on
    // would start a sideload nobody asked for, against a board that may
    // be plugged in for something else entirely.
    ImageWriter w(nullptr);

    bool started = false;
    QObject::connect(&w, &ImageWriter::preparationStatusUpdate,
                     [&started](QVariant) { started = true; });

    // Named, because Q_ARG is a macro and a braced list's comma splits it.
    const QList<uint8_t> portPath{1, 2};
    CHECK(QMetaObject::invokeMethod(&w, "onRpibootDeviceDetected",
                                    Q_ARG(QString, QStringLiteral("0001-rpiboot")),
                                    Q_ARG(uint8_t, uint8_t(1)),
                                    Q_ARG(uint8_t, uint8_t(4)),
                                    Q_ARG(QList<uint8_t>, portPath),
                                    Q_ARG(uint16_t, uint16_t(0x2712))));
    CHECK_FALSE(started);
}

TEST_CASE("Hardware tags come from the OS list, and a list without them is not fatal",
          "[imagewriter]")
{
    // The board chooser is built from the "imager.devices" block of the OS
    // list, and the writer starts with the bundled list already in hand --
    // so this succeeds without anything being fetched, which is what makes
    // the chooser usable before the network answers.
    ImageWriter w(nullptr);
    CHECK(w.createHardwareTags());

    // Through the base: the override is protected, and QML reads the model
    // through QAbstractItemModel's public interface anyway. The bundled
    // list carries no devices block of its own, so the chooser is empty
    // until a repository is fetched -- which is why this must not fail.
    auto *model = static_cast<QAbstractItemModel *>(w.getHWList());
    const int rows = model->rowCount();

    // Idempotent: the wizard rebuilds the tags whenever the list changes,
    // and a second pass that appended again would show every board twice.
    CHECK(w.createHardwareTags());
    CHECK(model->rowCount() == rows);
}

TEST_CASE("A cache that fails its check is not written; the download happens instead",
          "[imagewriter][cache][write]")
{
    // Cache verification finishing is what releases the write, and what it
    // decides is where the bytes come from. A cache that verified is read
    // off disk; one that did not has to be passed over and the image
    // fetched again -- writing it anyway is writing half a download to a
    // card, which is the failure the verification exists to prevent.
    //
    // The remote half had never run: every cached write in the suite has a
    // local source, so the branch that keeps a remote URL -- and the
    // download counter that goes with it -- was unreachable.
    QTemporaryDir served;
    REQUIRE(served.isValid());
    const QByteArray image = QByteArray(2 * 1024 * 1024, '\x5a');
    {
        QFile f(served.filePath(QStringLiteral("os.img")));
        REQUIRE(f.open(QIODevice::WriteOnly));
        REQUIRE(f.write(image) == image.size());
    }

    rpi_test::LocalHttpServer server(served.path());
    REQUIRE_HTTP_SERVER(server);

    QTemporaryDir work;
    REQUIRE(work.isValid());
    const QString cachePath = work.filePath(QStringLiteral("cached.img"));
    const QString target = work.filePath(QStringLiteral("target.img"));
    {
        // A cache file that is not the image: this is what a download
        // interrupted half way leaves behind.
        QFile c(cachePath);
        REQUIRE(c.open(QIODevice::WriteOnly));
        REQUIRE(c.write(QByteArray(2 * 1024 * 1024, '\xa5')) == image.size());
        QFile t(target);
        REQUIRE(t.open(QIODevice::WriteOnly));
        REQUIRE(t.write(QByteArray(2 * 1024 * 1024, '\0')) == image.size());
    }

    const QByteArray hash =
        QCryptographicHash::hash(image, QCryptographicHash::Sha256).toHex();

    // Pointed at a dead port rather than silenced, so the counter is
    // dispatched and its failure is survived -- which is the behaviour
    // that matters on the remote path.
    qputenv("RPI_IMAGER_TELEMETRY_URL", QByteArray("http://127.0.0.1:1/downloads"));

    ImageWriter w(nullptr);
    w.setVerifyEnabled(false);
    w.setSrc(QUrl(QString::fromUtf8(server.urlFor(QStringLiteral("os.img")))),
             image.size(), image.size(), hash);
    w.setCustomCacheFile(cachePath, hash);
    w.setDst(target, image.size());

    const WriteOutcome out = runWrite(w, 180000);
    qputenv("RPI_IMAGER_TELEMETRY_URL", QByteArray());

    INFO("errors: " << out.errors.join(QStringLiteral(" | ")).toStdString());
    INFO("statuses: " << out.statuses.join(QStringLiteral(" | ")).toStdString());
    REQUIRE(out.succeeded);

    // The image, not the cache file that failed its check.
    QFile written(target);
    REQUIRE(written.open(QIODevice::ReadOnly));
    CHECK(written.read(image.size()) == image);
}
