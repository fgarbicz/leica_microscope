#include "PlatformUi.h"

#include "camera/usb/UsbDevice.h"

#include <QApplication>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHash>
#include <QMessageBox>
#include <QMimeDatabase>
#include <QPointer>
#include <QProcess>
#include <QProgressDialog>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QUrl>

#ifdef Q_OS_LINUX
// Qt6::DBus is linked on Linux only (see CMakeLists.txt).
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#endif

namespace lm {

namespace {

#if defined(Q_OS_WIN) || defined(Q_OS_LINUX)
// Only the platforms that have a camera-access step below need these helpers.

// Looks for `relative` next to the executable, then in the directories above
// it: the Windows install has <app>/driver/..., a development build has
// <repo>/driver/... several levels up from build/bin. An installed Linux build
// has its files in <prefix>/share/dmimaging/ beside <prefix>/bin (see
// CMakeLists.txt), or wherever XDG_DATA_DIRS points.
#ifdef Q_OS_LINUX
// True when this executable lies inside the AppDir named by $APPDIR, i.e. it was started from its own AppImage.
bool runningFromAppImage()
{
    const QString appDir = QDir::cleanPath(qEnvironmentVariable("APPDIR"));
    if (appDir.isEmpty() || appDir == QLatin1String("."))
        return false;
    const QString exeDir = QDir::cleanPath(QCoreApplication::applicationDirPath());
    return exeDir == appDir || exeDir.startsWith(appDir + QLatin1Char('/'));
}
#endif

QString findResource(const QString &relative)
{
#ifdef Q_OS_LINUX
    // In an AppImage the executable is in /tmp/.mount_XXXX/usr/bin, and the walk up from there would reach /tmp,
    // where any local user could plant driver/install_udev_rule.sh for the elevated installer to run. Take the
    // files from inside the AppImage only.
    // (APPDIR alone is not enough: a normally installed DM Imaging started from another program's AppImage
    // inherits that variable)
    const QString appDir = runningFromAppImage() ? qEnvironmentVariable("APPDIR") : QString();
    if (!appDir.isEmpty()) {
        const QString inside = QDir(appDir).filePath(QStringLiteral("usr/share/dmimaging/") + relative);
        return QFileInfo::exists(inside) ? QDir::cleanPath(inside) : QString();
    }
#endif
    QDir d(QCoreApplication::applicationDirPath());
    for (int i = 0; i < 6; ++i) {
        const QString p = d.filePath(relative);
        if (QFileInfo::exists(p))
            return p;
        if (!d.cdUp())
            break;
    }
#ifdef Q_OS_LINUX
    const QString shared = QDir(QCoreApplication::applicationDirPath())
                               .filePath(QStringLiteral("../share/dmimaging/") + relative);
    if (QFileInfo::exists(shared))
        return QDir::cleanPath(shared);
    const QString located =
        QStandardPaths::locate(QStandardPaths::GenericDataLocation, QStringLiteral("dmimaging/") + relative);
    if (!located.isEmpty())
        return located;
#endif
    return {};
}

// Shows the output of a helper process in an expandable "Details" box.
QString reportResult(QWidget *parent, bool ok, const QString &title, const QString &okText, const QString &failText,
                     const QString &details)
{
    QMessageBox box(ok ? QMessageBox::Information : QMessageBox::Warning, title, ok ? okText : failText,
                    QMessageBox::Ok, parent);
    box.setWindowModality(Qt::WindowModal);
    if (!details.trimmed().isEmpty())
        box.setDetailedText(details);
    box.exec();
    return ok ? QObject::tr("Camera access configured") : QObject::tr("Camera setup failed");
}

// Runs an installer (elevated by pkexec or PowerShell) without blocking the
// interface. It can take minutes - the user answers a password or UAC prompt -
// and must never be killed half-way, so there is no timeout and no cancel: a
// busy dialog stays up until the process ends by itself. The process has no
// parent, so closing the window that started it does not kill it either.
void runInstaller(QWidget *parent, const QString &program, const QStringList &args, const QString &title,
                  const QString &okText, const QString &failText, std::function<void(const QString &)> done)
{
    auto *proc = new QProcess;
    proc->setProcessChannelMode(QProcess::MergedChannels);
    auto *busy = new QProgressDialog(QObject::tr("Installing… Answer the permission request if one appears."),
                                     QString(), 0, 0, parent);
    busy->setWindowTitle(title);
    busy->setWindowModality(Qt::WindowModal);
    busy->setCancelButton(nullptr);
    busy->setMinimumDuration(0);
    busy->setAttribute(Qt::WA_DeleteOnClose);
    busy->show();
    QPointer<QWidget> owner = parent;
    QPointer<QProgressDialog> dialog = busy;
    auto finish = [=](bool ok, const QString &extra) {
        if (dialog)
            dialog->close();
        const QString out = QString::fromLocal8Bit(proc->readAll()) + extra;
        proc->deleteLater();
        const QString status = reportResult(owner, ok, title, okText, failText, out);
        if (done)
            done(status);
    };
    QObject::connect(proc, &QProcess::finished, proc, [=](int code, QProcess::ExitStatus st) {
        finish(st == QProcess::NormalExit && code == 0, QString());
    });
    QObject::connect(proc, &QProcess::errorOccurred, proc, [=](QProcess::ProcessError e) {
        // the other errors end in finished() as well
        if (e == QProcess::FailedToStart)
            finish(false, QObject::tr("%1 could not be started: %2").arg(program, proc->errorString()));
    });
    proc->start(program, args);
}

#endif // Q_OS_WIN || Q_OS_LINUX

} // namespace

namespace {
// The extensions in one filter, "TIFF 16-bit (*.tif *.tiff)" -> {"tif", "tiff"}.
// "*" and "*.*" (all files) give none.
QStringList filterExtensions(const QString &filter)
{
    static const QRegularExpression pattern(QStringLiteral("\\*\\.([A-Za-z0-9_]+)"));
    QStringList exts;
    for (auto it = pattern.globalMatch(filter); it.hasNext();)
        exts << it.next().captured(1);
    return exts;
}
} // namespace

QString getSaveFileName(QWidget *parent, const QString &caption, const QString &dir, const QString &filter,
                        QString *selectedFilter)
{
    const QStringList filters = filter.split(QStringLiteral(";;"), Qt::SkipEmptyParts);
    QStringList known;
    for (const QString &f : filters)
        known << filterExtensions(f);
    QString start = dir;
    QString chosenFilter = selectedFilter ? *selectedFilter : QString();
    for (;;) {
        QString path = QFileDialog::getSaveFileName(parent, caption, start, filter, &chosenFilter);
        if (selectedFilter)
            *selectedFilter = chosenFilter;
        if (path.isEmpty())
            return {};
        if (known.contains(QFileInfo(path).suffix(), Qt::CaseInsensitive))
            return path;
        const QStringList exts = filterExtensions(chosenFilter.isEmpty() ? filters.value(0) : chosenFilter);
        if (exts.isEmpty())
            return path; // "All files": the name is what the user typed
        path += QLatin1Char('.') + exts.first();
        // the dialog confirmed overwriting the name it returned, not this one
        if (!QFileInfo::exists(path)
            || QMessageBox::question(parent, caption,
                                     QObject::tr("%1 already exists. Replace it?").arg(QFileInfo(path).fileName()),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
                   == QMessageBox::Yes)
            return path;
        start = path; // ask again, starting from the name with its extension
    }
}

void revealInFileManager(const QString &path)
{
    const QFileInfo fi(path);
    if (!fi.exists()) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(fi.absolutePath()));
        return;
    }
#ifdef Q_OS_WIN
    // Explorer parses its own command line: "/select," and the quoted path must
    // reach it exactly like this. Passed as an argument list, Qt quotes the
    // whole "/select,C:\a b\c.tif" when the path has a space, and Explorer then
    // opens Documents instead.
    QProcess explorer;
    explorer.setProgram(QStringLiteral("explorer.exe"));
    explorer.setNativeArguments(
        QStringLiteral("/select,\"%1\"").arg(QDir::toNativeSeparators(fi.absoluteFilePath())));
    if (explorer.startDetached())
        return;
#elif defined(Q_OS_MACOS)
    if (QProcess::startDetached(QStringLiteral("open"), {QStringLiteral("-R"), fi.absoluteFilePath()}))
        return;
#elif defined(Q_OS_LINUX)
    // The freedesktop file manager interface selects the file; not every
    // desktop implements it, hence the fallback below.
    QDBusInterface fm(QStringLiteral("org.freedesktop.FileManager1"), QStringLiteral("/org/freedesktop/FileManager1"),
                      QStringLiteral("org.freedesktop.FileManager1"), QDBusConnection::sessionBus());
    if (fm.isValid()) {
        const QDBusReply<void> reply =
            fm.call(QStringLiteral("ShowItems"), QStringList{QUrl::fromLocalFile(fi.absoluteFilePath()).toString()},
                    QString());
        if (reply.isValid())
            return;
    }
#endif
    QDesktopServices::openUrl(QUrl::fromLocalFile(fi.absolutePath()));
}

bool openInImageViewer(const QString &path, QWidget *parent)
{
    if (!QFileInfo::exists(path)) {
        QMessageBox::warning(parent, QObject::tr("Open image"),
                             QObject::tr("%1 no longer exists (moved or deleted?).").arg(QDir::toNativeSeparators(path)));
        return false;
    }
    auto noViewer = [&] {
        QMessageBox::warning(parent, QObject::tr("Open image"),
                             QObject::tr("No program is set up to open %1 files. Choose a default image viewer for "
                                         "them in the system settings, or use %2.")
                                 .arg(QFileInfo(path).suffix().toUpper(), revealActionText()));
        return false;
    };
#ifdef Q_OS_LINUX
    // xdg-open reports success as soon as it starts, even when nothing can open
    // the file; ask for the default application first (skipped without xdg-mime),
    // once per file type and session
    static QHash<QString, bool> hasViewer;
    const QString mime = QMimeDatabase().mimeTypeForFile(path).name();
    if (!hasViewer.contains(mime)) {
        QProcess query;
        query.start(QStringLiteral("xdg-mime"), {QStringLiteral("query"), QStringLiteral("default"), mime});
        hasViewer[mime] = !(query.waitForFinished(2000) && query.exitStatus() == QProcess::NormalExit
                            && query.exitCode() == 0 && query.readAllStandardOutput().trimmed().isEmpty());
    }
    if (!hasViewer[mime])
        return noViewer();
#endif
    // ShellExecute on Windows, LaunchServices ("open") on macOS, xdg-open on Linux
    if (QDesktopServices::openUrl(QUrl::fromLocalFile(path)))
        return true;
    return noViewer();
}

bool cameraAccessSetupAvailable()
{
#if defined(Q_OS_WIN) || defined(Q_OS_LINUX)
    return true;
#else
    return false; // macOS opens a vendor-class device without a driver
#endif
}

QString cameraAccessSetupLabel()
{
#ifdef Q_OS_WIN
    return QObject::tr("Install / repair camera &driver…");
#elif defined(Q_OS_LINUX)
    return QObject::tr("Install camera &access rule (udev)…");
#else
    return QObject::tr("Camera &access…");
#endif
}

void setUpCameraAccess(QWidget *parent, std::function<void(const QString &)> done)
{
    auto finished = [&done](const QString &status) {
        if (done)
            done(status);
    };
#ifdef Q_OS_WIN
    const QString script = findResource(QStringLiteral("driver/install_driver.ps1"));
    if (script.isEmpty()) {
        QMessageBox::warning(parent, QObject::tr("Camera driver"),
                             QObject::tr("driver/install_driver.ps1 was not found."));
        finished(QObject::tr("Driver installer not found"));
        return;
    }
    if (QMessageBox::question(parent, QObject::tr("Camera driver"),
                              QObject::tr("Install (or repair) the USB driver for the Leica DMC6200 camera?\n\n"
                                          "Windows will ask for administrator permission."))
        != QMessageBox::Yes) {
        finished(QString());
        return;
    }
    runInstaller(parent, QStringLiteral("powershell.exe"),
                 {QStringLiteral("-NoProfile"), QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                  QStringLiteral("-File"), QDir::toNativeSeparators(script)},
                 QObject::tr("Camera driver"), QObject::tr("The camera driver was installed."),
                 QObject::tr("Driver installation failed. Check that you allowed the administrator request, "
                             "then try again. The details below say what went wrong."),
                 std::move(done));

#elif defined(Q_OS_LINUX)
    const QString rule = findResource(QStringLiteral("driver/70-leica-dmc6200.rules"));
    if (rule.isEmpty()) {
        QMessageBox::warning(parent, QObject::tr("Camera access"),
                             QObject::tr("driver/70-leica-dmc6200.rules was not found."));
        finished(QObject::tr("udev rule not found"));
        return;
    }
    if (QMessageBox::question(parent, QObject::tr("Camera access"),
                              QObject::tr("Install the udev rule that lets DM Imaging use the Leica DMC6200 without "
                                          "root?\n\nThe rule is copied to /etc/udev/rules.d/ and you will be asked for "
                                          "your password. Unplug and replug the camera afterwards."))
        != QMessageBox::Yes) {
        finished(QString());
        return;
    }
    // pkexec gives a graphical password prompt; without it the user has to run
    // driver/install_udev_rule.sh from a terminal. The helper is a bash script
    // (BASH_SOURCE, pipefail): /bin/sh is dash on Debian and cannot run it.
    QString helper = findResource(QStringLiteral("driver/install_udev_rule.sh"));
    const bool havePkexec = !QStandardPaths::findExecutable(QStringLiteral("pkexec")).isEmpty();
    // Inside an AppImage the resources sit in the user's FUSE mount, which root cannot read (no allow_other),
    // so the elevated command would fail with "Permission denied". Copy the rule and the helper to a private
    // temporary folder first and run them from there. The folder is left for the system to clean up, because
    // the installer runs after this function returns.
    // Only from an AppImage: an installed build runs the root-owned files under /usr/share as before, so that no
    // user-writable script is handed to root.
    QString ruleToInstall = rule;
    if (runningFromAppImage()) {
        QTemporaryDir staging(QDir::tempPath() + QStringLiteral("/dmimaging-udev-XXXXXX"));
        staging.setAutoRemove(false);
        const QString ruleCopy = staging.filePath(QStringLiteral("70-leica-dmc6200.rules"));
        if (!staging.isValid() || !QFile::copy(rule, ruleCopy)) {
            // without the copy the elevated command would read the AppImage mount and fail with "Permission denied"
            QMessageBox::warning(parent, QObject::tr("Camera access"),
                                 QObject::tr("The rule could not be copied to the temporary folder %1 (is it full or "
                                             "read-only?), so it cannot be installed from here.")
                                     .arg(QDir::toNativeSeparators(QDir::tempPath())));
            finished(QObject::tr("udev rule could not be staged"));
            return;
        }
        QFile::setPermissions(ruleCopy, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup
                                            | QFileDevice::ReadOther);
        ruleToInstall = ruleCopy;
        if (!helper.isEmpty()) {
            const QString helperCopy = staging.filePath(QStringLiteral("install_udev_rule.sh"));
            helper = QFile::copy(helper, helperCopy) ? helperCopy : QString();
        }
    }
    QString program;
    QStringList args;
    if (!helper.isEmpty() && havePkexec) {
        program = QStringLiteral("pkexec");
        args = {QStringLiteral("/bin/bash"), helper};
    } else if (havePkexec) {
        program = QStringLiteral("pkexec");
        // the same steps as install_udev_rule.sh: install, remove the old 99- file, reload, trigger
        args = {QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                QStringLiteral("install -m 0644 \"$1\" /etc/udev/rules.d/70-leica-dmc6200.rules && "
                               "rm -f /etc/udev/rules.d/99-leica-dmc6200.rules && "
                               "udevadm control --reload-rules && udevadm trigger --subsystem-match=usb"),
                QStringLiteral("sh"), ruleToInstall};
    } else {
        QMessageBox::information(parent, QObject::tr("Camera access"),
                                 QObject::tr("pkexec is not installed, so the rule cannot be installed from here.\n\n"
                                             "Run this in a terminal instead:\n\n    %1")
                                     .arg(helper.isEmpty()
                                              ? QStringLiteral("sudo install -m 0644 '%1' /etc/udev/rules.d/").arg(ruleToInstall)
                                              : QStringLiteral("sudo bash '%1'").arg(helper)));
        finished(QObject::tr("Install the udev rule manually"));
        return;
    }
    runInstaller(parent, program, args, QObject::tr("Camera access"),
                 QObject::tr("The access rule was installed. Unplug the camera and plug it back in."),
                 QObject::tr("The rule could not be installed. The details below say what went wrong; you can "
                             "also run driver/install_udev_rule.sh from a terminal."),
                 std::move(done));

#else
    QMessageBox::information(parent, QObject::tr("Camera access"),
                             QObject::tr("macOS needs no driver for the Leica camera: DM Imaging talks to it "
                                         "directly over USB.\n\nIf the camera is not found, unplug it for five "
                                         "seconds and plug it back in, and make sure no other imaging application "
                                         "has it open."));
    finished(QString());
#endif
}

QString revealActionText()
{
#ifdef Q_OS_WIN
    return QObject::tr("Show in Explorer");
#elif defined(Q_OS_MACOS)
    return QObject::tr("Show in Finder");
#else
    return QObject::tr("Show in file manager");
#endif
}

bool moveImageToTrash(const QString &path)
{
    // the image first: its sidecars only follow when it really went, otherwise
    // an image that is still there would lose its metadata and annotations
    if (!QFile::moveToTrash(path))
        return false;
    for (const QString &sidecar : sidecarsOf(path))
        if (QFileInfo::exists(sidecar) && !QFile::moveToTrash(sidecar))
            qWarning("could not move %s to the trash", qPrintable(sidecar));
    return true;
}

QStringList sidecarsOf(const QString &imagePath)
{
    return {imagePath + QStringLiteral(".json"), imagePath + QStringLiteral(".annotations.json")};
}

bool samePath(const QString &a, const QString &b)
{
    if (a.isEmpty() || b.isEmpty())
        return false;
    const QString ca = QDir::cleanPath(a), cb = QDir::cleanPath(b);
    if (ca == cb)
        return true;
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    if (ca.compare(cb, Qt::CaseInsensitive) != 0)
        return false;
    // The spellings differ only in case. That is one file only where the volume ignores case, which the folder
    // itself shows: there it can be reached under an upper-case and a lower-case spelling of its path. (The file
    // may be gone already, after a deletion or a rename, so it cannot be asked.)
    const QString dir = QFileInfo(ca).absolutePath();
    return QFileInfo::exists(dir.toUpper()) && QFileInfo::exists(dir.toLower());
#else
    return false;
#endif
}

bool renameImage(const QString &from, const QString &to, QString *error)
{
    const QStringList fromSide = sidecarsOf(from), toSide = sidecarsOf(to);
    auto sameFile = [](const QString &a, const QString &b) {
        // a change of case only, on a case-insensitive file system (Windows, macOS):
        // b "exists" but the folder has no entry spelled exactly like it.
        // (canonicalFilePath() keeps the case it is given on Windows, so it cannot tell.)
        const QFileInfo fb(b);
        return a.compare(b, Qt::CaseInsensitive) == 0
               && !fb.dir().entryList(QDir::Files | QDir::Hidden).contains(fb.fileName(), Qt::CaseSensitive);
    };
    // QFile::rename refuses a target that exists, which a change of case only is on
    // Windows and macOS: that goes through a temporary name
    auto move = [&](const QString &a, const QString &b) {
        if (QFile::rename(a, b))
            return true;
        if (a == b || !QFileInfo::exists(b) || !sameFile(a, b))
            return false;
        const QString tmp = a + QStringLiteral(".renaming");
        if (!QFile::rename(a, tmp))
            return false;
        if (QFile::rename(tmp, b))
            return true;
        QFile::rename(tmp, a);
        return false;
    };
    if (QFileInfo::exists(to) && !sameFile(from, to)) {
        *error = QObject::tr("%1 already exists.").arg(QFileInfo(to).fileName());
        return false;
    }
    for (int i = 0; i < fromSide.size(); ++i)
        if (QFileInfo::exists(fromSide[i]) && QFileInfo::exists(toSide[i]) && !sameFile(fromSide[i], toSide[i])) {
            *error = QObject::tr("%1 already exists.").arg(QFileInfo(toSide[i]).fileName());
            return false;
        }
    if (!move(from, to)) {
        *error = QObject::tr("%1 could not be renamed (in use, or no permission?).").arg(QFileInfo(from).fileName());
        return false;
    }
    QList<int> done;
    for (int i = 0; i < fromSide.size(); ++i) {
        if (!QFileInfo::exists(fromSide[i]))
            continue;
        if (!move(fromSide[i], toSide[i])) {
            // put back what was already renamed
            for (int j : done)
                move(toSide[j], fromSide[j]);
            const bool restored = move(to, from);
            *error = restored ? QObject::tr("%1 could not be renamed, so the image was left as it was.")
                                    .arg(QFileInfo(fromSide[i]).fileName())
                              : QObject::tr("%1 could not be renamed, and the image could not be given its old "
                                               "name back. It is now called %2.")
                                    .arg(QFileInfo(fromSide[i]).fileName(), QFileInfo(to).fileName());
            return false;
        }
        done << i;
    }
    return true;
}

QString invalidFileName(const QString &name)
{
    static const QRegularExpression forbidden(QStringLiteral("[\\\\/:*?\"<>|]"));
    if (name.trimmed().isEmpty())
        return QObject::tr("The name is empty.");
    if (name == QLatin1String(".") || name == QLatin1String(".."))
        return QObject::tr("\"%1\" is not a file name.").arg(name);
    if (name.contains(forbidden))
        return QObject::tr("A file name cannot contain any of  \\ / : * ? \" < > |");
    if (name != name.trimmed())
        return QObject::tr("A file name should not begin or end with a space.");
    return {};
}

QString trashName()
{
#ifdef Q_OS_WIN
    return QObject::tr("recycle bin");
#else
    return QObject::tr("Trash");
#endif
}

QString platformDescription()
{
    return QStringLiteral("%1 %2 · %3")
        .arg(QSysInfo::prettyProductName(), QSysInfo::currentCpuArchitecture(),
             QString::fromStdString(usb::Device::backendDescription()));
}

} // namespace lm
