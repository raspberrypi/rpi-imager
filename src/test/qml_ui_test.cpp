/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * Driven tests for the QML controls: real mouse clicks and key presses
 * against real instances, rather than the C++ behind them.
 */

#include <QtQuickTest/quicktest.h>

#include "imagewriter.h"
#include "drivelistmodel.h"
#include "hwlistmodel.h"
#include "oslistmodel.h"
#include "urlfmt.h"
#include "clipboardhelper.h"
#include "platformhelper.h"
#include "app_resources.h"
#include "nativefiledialog.h"
#include "drivelist/drivelist.h"
#include "test_scratch.h"

#include <QAccessible>
#include <QDesktopServices>
#include <QUrl>
#include <QCoreApplication>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFile>
#include <QTemporaryDir>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QQmlEngine>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtQml>

namespace {

constexpr const char *kUri = "RpiImager";

QString moduleDir()
{
    // RPI_QML_MODULE_OVERRIDE points the run at an instrumented copy of the
    // module (see tools/qml_coverage_instrument.py). Unset, which is every
    // ordinary run, this is the module the build generated.
    const QByteArray override = qgetenv("RPI_QML_MODULE_OVERRIDE");
    if (!override.isEmpty())
        return QString::fromLocal8Bit(override);
    return QStringLiteral(IMAGER_QML_MODULE_PARENT) + QStringLiteral("/RpiImager");
}

bool copyTree(const QString &from, const QString &to)
{
    if (!QDir().mkpath(to))
        return false;
    QDirIterator it(from, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString src = it.next();
        const QString rel = QDir(from).relativeFilePath(src);
        const QString dst = to + QLatin1Char('/') + rel;
        if (QFileInfo(src).isDir()) {
            if (!QDir().mkpath(dst))
                return false;
        } else {
            QDir().mkpath(QFileInfo(dst).absolutePath());
            if (!QFile::copy(src, dst))
                return false;
        }
    }
    return true;
}

// The generated module holds only what qt_add_qml_module put there. The fonts
// and icons the UI loads by relative URL come from src/qml.qrc under the
// matching "/qt/qml/RpiImager" prefix, so in the application they sit beside
// Style.qml in the resource system and resolve.
//
// Stripping the `prefer` line above moves the module onto disk and leaves them
// behind, silently: Style.qml's FontLoaders fail and QML falls back to whatever
// the platform offers. On Linux and macOS that is a system font, so the suite
// merely measured DejaVu rather than Roboto. On Windows the offscreen plugin
// offers nothing, so every glyph became a .notdef box.
bool copyQrcAssets(const QString &dest)
{
    for (const QString &sub : {QStringLiteral("fonts"), QStringLiteral("icons")}) {
        const QString from = QStringLiteral(IMAGER_QML_ASSET_DIR) + QLatin1Char('/') + sub;
        if (!QDir(from).exists())
            continue;
        if (!copyTree(from, dest + QLatin1Char('/') + sub))
            return false;
    }
    return true;
}

// Lives for the whole run: the engine resolves imports out of it lazily.
QTemporaryDir *importRoot()
{
    static QTemporaryDir dir;
    return &dir;
}

// Copy the generated module somewhere writable and drop the `prefer` line, so
// the .qml files next to the qmldir are what gets loaded.
bool prepareModule()
{
    static bool ready = [] {
        if (!importRoot()->isValid())
            return false;
        if (!QFile::exists(moduleDir() + QStringLiteral("/qmldir")))
            return false;

        const QString dest = importRoot()->path() + QStringLiteral("/RpiImager");
        if (!copyTree(moduleDir(), dest))
            return false;
        if (!copyQrcAssets(dest))
            return false;

        QFile in(dest + QStringLiteral("/qmldir"));
        if (!in.open(QIODevice::ReadOnly | QIODevice::Text))
            return false;
        const QStringList lines = QString::fromUtf8(in.readAll()).split(QLatin1Char('\n'));
        in.close();

        QFile out(dest + QStringLiteral("/qmldir"));
        if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
            return false;
        for (const QString &line : lines) {
            if (line.startsWith(QStringLiteral("prefer ")))
                continue;
            out.write(line.toUtf8() + "\n");
        }
        return true;
    }();
    return ready;
}

} // namespace

// Turns the accessibility flag on and off so a test can stand on both sides
// of it. This lives here rather than on PlatformHelper: production code
// should not carry a setter whose only caller is a test, and QAccessible's
// own setActive() is public API that needs nothing added to reach it.
class TestAccessibility : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE void setActive(bool active) { QAccessible::setActive(active); }
    Q_INVOKABLE bool isActive() const { return QAccessible::isActive(); }

    // What the platform bridge is handed for an item: the attached
    // properties in QML are not it. A password box's attached name, for
    // one, reads empty while its Label relation still names it.
    Q_INVOKABLE QVariantMap describe(QObject *item) const
    {
        QVariantMap out;
        QAccessibleInterface *iface = item ? QAccessible::queryAccessibleInterface(item) : nullptr;
        if (!iface)
            return out;
        const QAccessible::State st = iface->state();
        out["role"] = int(iface->role());
        out["name"] = iface->text(QAccessible::Name);
        out["description"] = iface->text(QAccessible::Description);
        out["checkable"] = bool(st.checkable);
        out["checked"] = bool(st.checked);
        out["passwordEdit"] = bool(st.passwordEdit);
        QStringList labelledBy;
        for (const auto &rel : iface->relations(QAccessible::Label))
            labelledBy << rel.first->text(QAccessible::Name);
        out["labelledBy"] = labelledBy;
        return out;
    }

    // Collects what ImageWriter::announceToScreenReader sends, in place of
    // the platform, which the offscreen plugin does not have.
    Q_INVOKABLE void recordAnnouncements()
    {
        s_announcements.clear();
        if (!s_installed) {
            s_previous = QAccessible::installUpdateHandler(&TestAccessibility::capture);
            s_installed = true;
        }
    }
    Q_INVOKABLE QStringList announcements() const { return s_announcements; }

private:
    static void capture(QAccessibleEvent *event)
    {
        if (event->type() == QAccessible::Announcement)
            s_announcements << static_cast<QAccessibleAnnouncementEvent *>(event)->message();
        else if (s_previous)
            s_previous(event);
    }
    static inline QStringList s_announcements;
    static inline QAccessible::UpdateHandler s_previous = nullptr;
    static inline bool s_installed = false;
};

// Counts which instrumented QML sites ran.
//
// QML has no coverage tool -- gcov cannot see it, and the compiler that
// would turn it into instrumentable C++ is not in the open-source Qt -- so
// the sites are counted by a probe injected into a copy of the source. This
// is what those probes call. It exists only when RPI_QML_COVERAGE_HITS names
// somewhere to write the result, so an ordinary run neither instruments nor
// counts anything.
// Puts a file on disk for a case that needs one.
class TestFiles : public QObject
{
    Q_OBJECT

public:
    // Returns the file:// URL of the written file, or an empty string if it
    // could not be written -- which a case should treat as a reason to fail
    // rather than to carry on against a path that is not there.
    Q_INVOKABLE QString write(const QString &name, const QString &contents)
    {
        if (!_dir.isValid())
            return QString();
        const QString filePath = _dir.filePath(name);
        QFile f(filePath);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return QString();
        const QByteArray bytes = contents.toUtf8();
        if (f.write(bytes) != bytes.size())
            return QString();
        f.close();
        return QUrl::fromLocalFile(filePath).toString();
    }

    // The same, from a list of byte values.
    //
    // write() above encodes the string as UTF-8, which is right for JSON and
    // wrong for a file that has to begin with particular bytes: gzip's 1f 8b
    // comes out as 1f c2 8b and nothing recognises it. A case that needs a
    // real magic number needs this one.
    Q_INVOKABLE QString writeBytes(const QString &name, const QVariantList &bytes)
    {
        if (!_dir.isValid())
            return QString();
        QByteArray raw;
        raw.reserve(bytes.size());
        for (const QVariant &v : bytes)
            raw.append(char(v.toUInt() & 0xFF));

        const QString filePath = _dir.filePath(name);
        QFile f(filePath);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return QString();
        if (f.write(raw) != raw.size())
            return QString();
        f.close();
        return QUrl::fromLocalFile(filePath).toString();
    }

    // The same file as a plain path, for the calls that want one.
    Q_INVOKABLE QString localPath(const QString &name) const
    {
        return _dir.isValid() ? _dir.filePath(name) : QString();
    }

    // How big a file in the scratch directory is, or -1 if it is not there.
    //
    // For the other direction: a case that asks the application to write a
    // file has to be able to look at what landed, and "no error was raised"
    // is not the same as "the file the user named exists". -1 rather than 0
    // so an empty file and a missing one can be told apart.
    Q_INVOKABLE qint64 sizeOf(const QString &name) const
    {
        if (!_dir.isValid())
            return -1;
        const QFileInfo fi(_dir.filePath(name));
        return fi.exists() ? fi.size() : -1;
    }

private:
    QTemporaryDir _dir;
};

// The writer the QML singleton hands out. Kept here so the harness can reach
// the same drive list the steps bind to, rather than a second one.
ImageWriter *g_qmlWriter = nullptr;

// Puts drives in the list a case needs to choose from.
//
// StorageSelectionStep binds its list to ImageWriterSingleton.getDriveList(),
// a DriveListModel filled by a thread that polls the machine's actual disks.
// A test cannot plug a card in, and must not go near the disks that are
// already there.
// Reads an environment variable from QML, so a chaos run can be replayed
// with the seed a failure printed instead of the whole set.
class TestEnv : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE QString value(const QString &name) const
    {
        return qEnvironmentVariable(name.toLocal8Bit().constData());
    }
};

// Drives the writer's eject state, which otherwise moves only behind a real
// write. The slots are protected; invokeMethod reaches them by name.
class TestEject : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE void start()
    {
        if (!QMetaObject::invokeMethod(g_qmlWriter, "onEjectStarted"))
            qFatal("TestEject: ImageWriter::onEjectStarted() is gone");
    }

    Q_INVOKABLE void finish(bool succeeded)
    {
        if (!QMetaObject::invokeMethod(g_qmlWriter, "onEjectFinished", Q_ARG(bool, succeeded)))
            qFatal("TestEject: ImageWriter::onEjectFinished(bool) is gone");
    }
};

class TestDrives : public QObject
{
    Q_OBJECT

public:
    // Each entry is an object: device, description, size, and the flags that
    // decide whether a row can be chosen at all.
    Q_INVOKABLE void set(const QVariantList &drives)
    {
        DriveListModel *model = driveList();
        if (!model)
            return;

        // Stop the poller first, or the next tick replaces these rows with
        // whatever disks are actually in the machine running the suite --
        // which is also what the list holds before this is called, and the
        // reason a case cannot simply assume it starts empty.
        model->stopPolling();

        std::vector<Drivelist::DeviceDescriptor> list;
        list.reserve(static_cast<size_t>(drives.size()));
        for (const QVariant &v : drives) {
            const QVariantMap m = v.toMap();
            Drivelist::DeviceDescriptor d;
            d.device = m.value(QStringLiteral("device"),
                               QStringLiteral("/dev/sdz")).toString().toStdString();
            d.description = m.value(QStringLiteral("description"),
                                    QStringLiteral("Test device")).toString().toStdString();
            d.size = m.value(QStringLiteral("size"), 32000000000ULL).toULongLong();
            // A row the chooser will show at all: the list drops anything
            // that is neither removable nor a system disk.
            d.isUSB = m.value(QStringLiteral("isUsb"), true).toBool();
            d.isRemovable = m.value(QStringLiteral("isRemovable"), true).toBool();
            d.isSCSI = m.value(QStringLiteral("isScsi"), false).toBool();
            d.isSystem = m.value(QStringLiteral("isSystem"), false).toBool();
            d.isReadOnly = m.value(QStringLiteral("isReadOnly"), false).toBool();
            d.isVirtual = m.value(QStringLiteral("isVirtual"), false).toBool();
            for (const QString &mp : m.value(QStringLiteral("mountpoints")).toStringList())
                d.mountpoints.push_back(mp.toStdString());
            list.push_back(d);
        }
        model->processDriveList(list);
    }

    // Back to an empty list. Polling stays stopped: restarting it would let
    // the machine's own disks back in, and every file in the run shares this
    // model, so an empty frozen list is the tidiest thing to leave behind.
    Q_INVOKABLE void clear()
    {
        if (DriveListModel *model = driveList()) {
            model->stopPolling();
            model->processDriveList({});
        }
    }

    Q_INVOKABLE int count()
    {
        DriveListModel *model = driveList();
        return model ? model->rowCount(QModelIndex()) : -1;
    }

private:
    static DriveListModel *driveList()
    {
        return g_qmlWriter ? g_qmlWriter->getDriveList() : nullptr;
    }
};

class QmlCoverage : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE void hit(int id) { ++_hits[id]; }

    void writeTo(const QString &path) const
    {
        QJsonObject counts;
        for (auto it = _hits.cbegin(); it != _hits.cend(); ++it)
            counts.insert(QString::number(it.key()), it.value());
        QFile out(path);
        if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return;
        out.write(QJsonDocument(counts).toJson(QJsonDocument::Compact));
    }

private:
    QHash<int, int> _hits;
};

QmlCoverage *coverageCounter()
{
    static QmlCoverage *counter = [] {
        if (qEnvironmentVariableIsEmpty("RPI_QML_COVERAGE_HITS"))
            return static_cast<QmlCoverage *>(nullptr);
        auto *c = new QmlCoverage;
        // Written on the way out rather than per hit: the probes fire in
        // tight loops inside bindings, and a run writes tens of thousands.
        qAddPostRoutine([] {
            if (auto *existing = coverageCounter())
                existing->writeTo(QString::fromLocal8Bit(qgetenv("RPI_QML_COVERAGE_HITS")));
        });
        return c;
    }();
    return counter;
}

// Takes the URLs QML hands straight to Qt.openUrlExternally, which never pass
// through ImageWriter and would otherwise open on the desktop running the run.
class TestUrlSink : public QObject
{
    Q_OBJECT

public slots:
    void open(const QUrl &url) { qDebug() << "Sandboxed, not opening:" << url; }
};

class Setup : public QObject
{
    Q_OBJECT

public:
    Setup() = default;

public slots:
    void applicationAvailable()
    {
        initAppResources();
        rpi_imager_test::useScratchPaths(QStringLiteral("qml_ui_test"));

        // The same thing --qml-file-dialogs does when a user passes it.
        //
        // Where a desktop portal is running, the file-picker buttons open a
        // native modal and wait for a person to answer it. Offscreen there is
        // nobody, so the run stops on the first one -- which is why the
        // handlers behind those buttons had no tests at all. Forced onto the
        // in-app dialogs they are ordinary QML and can be driven, and the
        // suite behaves the same on a machine with a portal and one without.
        NativeFileDialog::setForceQmlDialogs(true);

        // The storms click every help link and settings button they reach. On
        // macOS each Wi-Fi step also waited 30 s on an unanswered keychain
        // prompt, nine times a run.
        ImageWriter::setDesktopSandboxed(true);
        static TestUrlSink urlSink;
        for (const char *scheme : {"http", "https", "file", "mailto",
                                   "x-apple.systempreferences"})
            QDesktopServices::setUrlHandler(QString::fromLatin1(scheme), &urlSink, "open");

        // The types the components reference. Registered by hand for the same
        // reason qml_load_test does it: the generated registration function
        // lives in the application target, not here.
        qmlRegisterUncreatableType<DriveListModel>(kUri, 1, 0, "DriveListModel",
                                                   QStringLiteral("Created by C++"));
        qmlRegisterUncreatableType<HWListModel>(kUri, 1, 0, "HWListModel",
                                                QStringLiteral("Created by C++"));
        qmlRegisterUncreatableType<OSListModel>(kUri, 1, 0, "OSListModel",
                                                QStringLiteral("Created by C++"));
        qmlRegisterSingletonType<UrlFmt>(kUri, 1, 0, "UrlFmt",
                                         [](QQmlEngine *, QJSEngine *) -> QObject * {
                                             return new UrlFmt;
                                         });

        // The controls reference these two directly -- ImTextField's context
        // menu reads ClipboardHelper.hasText, and every animation duration
        // goes through PlatformHelper.prefersReducedMotion. Unregistered they
        // are a ReferenceError at first paint rather than a load failure, so
        // the component still instantiates and the tests still pass while the
        // menu and the motion settings quietly do nothing.
        qmlRegisterSingletonType<ClipboardHelper>(kUri, 1, 0, "ClipboardHelper",
                                                  [](QQmlEngine *, QJSEngine *) -> QObject * {
                                                      return new ClipboardHelper;
                                                  });
        qmlRegisterSingletonType<PlatformHelper>(kUri, 1, 0, "PlatformHelper",
                                                 [](QQmlEngine *, QJSEngine *) -> QObject * {
                                                     return new PlatformHelper;
                                                 });

        // Style.qml asks the writer whether this is a kiosk build, and its
        // font scale hangs off the same object. Without it every point size
        // resolves to zero, so the controls lay out at nothing and anything
        // that clicks at a coordinate misses. The application owns this
        // instance the same way main() does.
        // No test fetches the production OS list. Both Retry buttons call
        // beginOSListFetch() and a storm clicks them, so a run pulled 210 kB
        // from downloads.raspberrypi.com -- putting the network inside a
        // seeded sequence, which is why one seed leaked on some runs and not
        // others. Six files also reset the repository through
        // refreshOsListFromDefaultUrl(), so the default is redirected rather
        // than just _repo. The fixture is the production list with every
        // icon and the update URL removed.
        if (qEnvironmentVariableIsEmpty("RPI_IMAGER_OSLIST_URL")) {
            qputenv("RPI_IMAGER_OSLIST_URL",
                    QUrl::fromLocalFile(
                        QStringLiteral(QUICK_TEST_SOURCE_DIR "/fixtures/os_list.json"))
                        .toEncoded());
        }

        static ImageWriter writer(nullptr);
        ImageWriter::setQmlInstance(&writer);
        g_qmlWriter = &writer;
        qmlRegisterSingletonType<ImageWriter>(kUri, 1, 0, "ImageWriterSingleton",
                                              [](QQmlEngine *e, QJSEngine *j) -> QObject * {
                                                  return ImageWriter::create(e, j);
                                              });

        qmlRegisterSingletonType<TestAccessibility>(kUri, 1, 0, "TestAccessibility",
                                                    [](QQmlEngine *, QJSEngine *) -> QObject * {
                                                        return new TestAccessibility;
                                                    });

        qmlRegisterSingletonType<TestFiles>(kUri, 1, 0, "TestFiles",
                                            [](QQmlEngine *, QJSEngine *) -> QObject * {
                                                return new TestFiles;
                                            });

        qmlRegisterSingletonType<TestDrives>(kUri, 1, 0, "TestDrives",
                                             [](QQmlEngine *, QJSEngine *) -> QObject * {
                                                 return new TestDrives;
                                             });

        qmlRegisterSingletonType<TestEnv>(kUri, 1, 0, "TestEnv",
                                          [](QQmlEngine *, QJSEngine *) -> QObject * {
                                              return new TestEnv;
                                          });

        qmlRegisterSingletonType<TestEject>(kUri, 1, 0, "TestEject",
                                            [](QQmlEngine *, QJSEngine *) -> QObject * {
                                                return new TestEject;
                                            });
    }

    void qmlEngineAvailable(QQmlEngine *engine)
    {
        if (prepareModule())
            engine->addImportPath(importRoot()->path());

        // Where the module actually got copied to. A test that wants to
        // load main.qml -- the application entry, which is not an exported
        // type -- has to name a file, and naming the one in the source tree
        // would bypass the instrumented copy and report the file as never
        // run while a test was driving it.
        engine->globalObject().setProperty(
            QStringLiteral("__qmlModuleRoot"),
            QUrl::fromLocalFile(importRoot()->path() + QStringLiteral("/RpiImager/")).toString());

        // A global rather than a registered singleton: the probe is injected
        // into files that already have their own imports, and adding one to
        // each of them would be a much larger edit to get wrong.
        if (auto *counter = coverageCounter()) {
            QQmlEngine::setObjectOwnership(counter, QQmlEngine::CppOwnership);
            engine->globalObject().setProperty(QStringLiteral("__qmlcov"),
                                               engine->newQObject(counter));
        }
    }
};

QUICK_TEST_MAIN_WITH_SETUP(qml_ui, Setup)

#include "qml_ui_test.moc"
