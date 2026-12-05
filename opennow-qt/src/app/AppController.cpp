#include "app/AppController.h"
#include "media/MediaPaths.h"

#include <algorithm>
#include <cmath>
#include <QCoreApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QFutureWatcher>
#include <QPromise>
#include <QThreadPool>
#include <QUuid>
#include <QGuiApplication>
#include <QKeySequence>
#include <QPixmap>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScreen>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>
#include <QUrlQuery>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QWindow>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <utility>

using namespace Qt::StringLiterals;

AppController::AppController(QObject *parent)
    : QObject(parent)
    , m_route(u"home"_s)
{
}

int AppController::screenDpi(QWindow *window) const
{
    const QScreen *screen = window ? window->screen() : nullptr;
    if (!screen) {
        if (const QWindow *focus = QGuiApplication::focusWindow())
            screen = focus->screen();
    }
    if (!screen)
        screen = QGuiApplication::primaryScreen();
    if (!screen)
        return 96;

    // Universal: native pixels / panel mm.
    // size() is logical points; × devicePixelRatio → framebuffer pixels.
    // Fixes Mac Retina where physicalDotsPerInch() alone under-reports (~128 vs ~255).
    // Win/Linux: same formula when EDID physicalSize is present.
    const qreal dpr = std::max<qreal>(1.0, screen->devicePixelRatio());
    const QSizeF logical = screen->size();
    const QSizeF mm = screen->physicalSize();
    if (logical.width() > 0.0 && logical.height() > 0.0
            && mm.width() > 0.0 && mm.height() > 0.0) {
        const qreal dpiX = (logical.width() * dpr) * 25.4 / mm.width();
        const qreal dpiY = (logical.height() * dpr) * 25.4 / mm.height();
        const qreal dpi = 0.5 * (dpiX + dpiY);
        if (std::isfinite(dpi) && dpi >= 72.0 && dpi <= 480.0)
            return qRound(dpi);
    }

    const qreal dpi = screen->physicalDotsPerInch();
    if (qIsFinite(dpi) && dpi >= 72.0 && dpi <= 480.0)
        return qRound(dpi);
    return qRound(96.0 * dpr);
}

void AppController::setConsoleLaunchInputBlocked(bool blocked)
{
    if (m_consoleLaunchInputBlocked == blocked) return;
    m_consoleLaunchInputBlocked = blocked;
    emit consoleLaunchInputBlockedChanged();
}

void AppController::setConsoleLaunchInputDraining(bool draining)
{
    if (m_consoleLaunchInputDraining == draining) return;
    m_consoleLaunchInputDraining = draining;
    emit consoleLaunchInputDrainingChanged();
}

QString AppController::shortcutFromKey(int key, int modifiers) const
{
    const bool supported = (key >= Qt::Key_A && key <= Qt::Key_Z)
        || (key >= Qt::Key_0 && key <= Qt::Key_9)
        || (key >= Qt::Key_F1 && key <= Qt::Key_F24)
        || key == Qt::Key_Return || key == Qt::Key_Enter || key == Qt::Key_Escape
        || key == Qt::Key_Backspace || key == Qt::Key_Tab || key == Qt::Key_Space
        || key == Qt::Key_Left || key == Qt::Key_Right || key == Qt::Key_Up
        || key == Qt::Key_Down || key == Qt::Key_Insert || key == Qt::Key_Delete
        || key == Qt::Key_Home || key == Qt::Key_End || key == Qt::Key_PageUp
        || key == Qt::Key_PageDown || key == Qt::Key_Print || key == Qt::Key_Pause;
    if (!supported)
        return {};
    constexpr auto allowed = Qt::ControlModifier | Qt::ShiftModifier
        | Qt::AltModifier | Qt::MetaModifier;
    if ((modifiers & ~static_cast<int>(allowed)) != 0)
        return {};
    return QKeySequence(QKeyCombination(Qt::KeyboardModifiers(modifiers),
                        static_cast<Qt::Key>(key))).toString(QKeySequence::PortableText);
}

QString AppController::normalizeShortcut(const QString &shortcut) const
{
    if (shortcut.size() > 80)
        return {};
    const QKeySequence sequence(shortcut, QKeySequence::PortableText);
    if (sequence.count() != 1)
        return {};
    return shortcutFromKey(sequence[0].key(), static_cast<int>(sequence[0].keyboardModifiers()));
}

QString AppController::route() const
{
    return m_route;
}

QString AppController::backRoute() const
{
    return m_routeHistory.isEmpty() ? QString{} : m_routeHistory.constLast();
}

QString AppController::overlay() const
{
    return m_overlay;
}

bool AppController::reducedMotion() const
{
    return m_reducedMotion;
}

int AppController::controllerCount() const
{
    return m_controllerCount;
}

QString AppController::inputMode() const
{
    return m_inputMode;
}

bool AppController::navigate(const QString &route)
{
    if (!routes().contains(route) || route == m_route) {
        return false;
    }

    if (!m_overlay.isEmpty()) {
        applyOverlay({});
    }

    m_routeHistory.push_back(m_route);
    m_route = route;
    emit routeChanged();
    return true;
}

bool AppController::navigateFromLastPrimary(const QString &route)
{
    if (!routes().contains(route) || route == m_route) {
        return false;
    }

    if (!m_overlay.isEmpty()) {
        applyOverlay({});
    }

    auto routeStack = m_routeHistory;
    routeStack.push_back(m_route);
    qsizetype primaryIndex = -1;
    for (qsizetype index = routeStack.size() - 1; index >= 0; --index) {
        if (primaryRoutes().contains(routeStack.at(index))) {
            primaryIndex = index;
            break;
        }
    }

    m_routeHistory = primaryIndex >= 0
        ? routeStack.mid(0, primaryIndex + 1)
        : QVector<QString>{u"home"_s};
    m_route = route;
    emit routeChanged();
    return true;
}

bool AppController::showOverlay(const QString &overlay)
{
    if ((!overlay.isEmpty() && !overlays().contains(overlay)) || overlay == m_overlay) {
        return false;
    }

    return applyOverlay(overlay);
}

bool AppController::goBack()
{
    if (!m_overlay.isEmpty()) {
        return applyOverlay({});
    }

    if (m_routeHistory.isEmpty()) {
        return false;
    }

    m_route = m_routeHistory.takeLast();
    emit routeChanged();
    return true;
}

void AppController::setOverlayTransitionGuard(std::function<bool(bool)> guard)
{
    m_overlayTransitionGuard = std::move(guard);
}

bool AppController::applyOverlay(const QString &overlay)
{
    if (m_overlayTransitionGuard && !m_overlayTransitionGuard(!overlay.isEmpty())) {
        return false;
    }
    m_overlay = overlay;
    emit overlayChanged();
    return true;
}

bool AppController::cyclePrimaryRoute(int direction)
{
    const auto &items = primaryRoutes();
    const auto current = m_overlay == u"friends"_s ? u"friends"_s
        : m_route.startsWith(u"settings"_s) || m_route == u"controllers"_s
            ? u"settings"_s : m_route;
    auto index = items.indexOf(current);
    if (index < 0) {
        index = 0;
    } else {
        const auto delta = direction < 0 ? -1 : 1;
        index = (index + delta + items.size()) % items.size();
    }
    const auto &target = items.at(index);
    if (target == u"friends"_s)
        return showOverlay(target);
    if (target == m_route)
        return showOverlay({});
    return navigate(target);
}

bool AppController::cycleGuidePage(int direction)
{
    static const QStringList pages{
        u"guide-session"_s,
        u"guide-controls"_s,
        u"guide-media"_s,
        u"guide-shortcuts"_s,
    };
    auto index = pages.indexOf(m_overlay);
    if (index < 0) return false;
    const auto delta = direction < 0 ? -1 : 1;
    index = (index + delta + pages.size()) % pages.size();
    return showOverlay(pages.at(index));
}

QStringList AppController::supportedRoutes() const
{
    return routes();
}

bool AppController::openExternalUrl(const QString &value) const
{
    const QUrl url(value);
    if (!url.isValid() || (url.scheme() != u"https"_s && url.scheme() != u"http"_s)) {
        return false;
    }
    return QDesktopServices::openUrl(url);
}

bool AppController::openLocalPath(const QString &value, bool reveal) const
{
    const QFileInfo info(value);
    if (!info.isAbsolute() || !info.exists()) {
        return false;
    }
    const auto target = reveal && info.isFile() ? info.absolutePath() : info.absoluteFilePath();
    return QDesktopServices::openUrl(QUrl::fromLocalFile(target));
}

QString AppController::readClipboardText() const
{
    const auto *clipboard = QGuiApplication::clipboard();
    if (!clipboard) return {};
    auto text = clipboard->text(QClipboard::Clipboard).left(65'536);
    text.remove(QChar::Null);
    return text;
}

bool AppController::writeClipboardText(const QString &value) const
{
    auto *clipboard = QGuiApplication::clipboard();
    if (!clipboard) return false;
    auto text = value.left(65'536);
    text.remove(QChar::Null);
    if (text.isEmpty()) return false;
    clipboard->setText(text, QClipboard::Clipboard);
    return clipboard->text(QClipboard::Clipboard) == text;
}

QString AppController::normalizeNativeStreamerExecutable(const QString &urlOrPath) const
{
    const QUrl candidate(urlOrPath);
    const auto path = candidate.isLocalFile() ? candidate.toLocalFile() : urlOrPath;
    const QFileInfo info(path);
    if (!info.isAbsolute() || !info.isFile()) return {};
#ifdef Q_OS_WIN
    if (info.suffix().compare(u"exe"_s, Qt::CaseInsensitive) != 0) return {};
#else
    if (!info.isExecutable()) return {};
#endif
    return info.canonicalFilePath();
}

bool AppController::copyScreenshotTo(const QString &sourcePath,
                                     const QString &destinationUrlOrPath) const
{
    const QFileInfo source(sourcePath);
    if (!source.isAbsolute() || !source.isFile() || source.size() < 0
            || source.size() > 512LL * 1024 * 1024) {
        return false;
    }
    const auto screenshotsPath = mediaScreenshotsDirectory();
    if (screenshotsPath.isEmpty()) return false;
    const QDir screenshots(screenshotsPath);
    if (!screenshots.exists()
            || QDir::cleanPath(source.absolutePath()) != QDir::cleanPath(screenshotsPath)) {
        return false;
    }
    const auto sourceSuffix = source.suffix().toLower();
    if (!QStringList{u"png"_s, u"jpg"_s, u"jpeg"_s, u"webp"_s}.contains(sourceSuffix)) {
        return false;
    }
    const QUrl destinationUrl(destinationUrlOrPath);
    const auto destinationPath = destinationUrl.isLocalFile()
        ? destinationUrl.toLocalFile() : destinationUrlOrPath;
    const QFileInfo destination(destinationPath);
    if (!destination.isAbsolute() || destination.absoluteFilePath() == source.absoluteFilePath()) {
        return false;
    }
    QFile input(source.absoluteFilePath());
    QSaveFile output(destination.absoluteFilePath());
    if (!input.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly)) return false;
    while (!input.atEnd()) {
        const auto chunk = input.read(1024 * 1024);
        if (chunk.isEmpty() && input.error() != QFile::NoError) {
            output.cancelWriting();
            return false;
        }
        if (output.write(chunk) != chunk.size()) {
            output.cancelWriting();
            return false;
        }
    }
    return output.commit();
}

bool AppController::openThemeDirectory() const
{
    const auto base = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (base.isEmpty()) return false;
    QDir directory(base);
    if (!directory.mkpath(u"themes"_s)) return false;
    return QDesktopServices::openUrl(QUrl::fromLocalFile(directory.filePath(u"themes"_s)));
}

void AppController::setScreenshotCapture(std::function<bool()> capture)
{
    m_screenshotCapture = std::move(capture);
}

bool AppController::captureStreamScreenshot(const QString &gameTitle)
{
    if (m_screenshotPending || !m_screenshotCapture) return false;
    m_screenshotPending = true;
    m_screenshotTitle = gameTitle.left(256);
    if (m_screenshotCapture()) return true;
    m_screenshotPending = false;
    m_screenshotTitle.clear();
    return false;
}

void AppController::saveStreamScreenshot(const QImage &image)
{
    if (!m_screenshotPending) return;
    if (image.isNull() || image.width() > 3840 || image.height() > 2160) {
        m_screenshotPending = false;
        m_screenshotTitle.clear();
        emit streamScreenshotSaved({});
        return;
    }
    auto safeTitle = std::exchange(m_screenshotTitle, {}).trimmed();
    safeTitle.replace(QRegularExpression(uR"([^A-Za-z0-9._-]+)"_s), u"-"_s);
    safeTitle = safeTitle.left(72).trimmed();
    if (safeTitle.isEmpty()) safeTitle = u"OpenNOW"_s;
    const auto stamp = QDateTime::currentDateTimeUtc().toString(u"yyyyMMdd-HHmmss-zzz"_s);
    const auto directory = mediaScreenshotsDirectory();
    const auto filename = safeTitle + u"-"_s + stamp + u"-"_s
        + QUuid::createUuid().toString(QUuid::WithoutBraces) + u".png"_s;
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher] {
        m_screenshotPending = false;
        const auto path = watcher->result();
        watcher->deleteLater();
        emit streamScreenshotSaved(path);
    });
    QPromise<QString> promise;
    watcher->setFuture(promise.future());
    QThreadPool::globalInstance()->start([promise = std::move(promise), image,
                                         directory, filename]() mutable {
        promise.start();
        QString saved;
        if (!directory.isEmpty() && QDir().mkpath(directory)) {
            const auto path = QDir(directory).filePath(filename);
            QSaveFile file(path);
            if (file.open(QIODevice::WriteOnly) && image.save(&file, "PNG") && file.commit())
                saved = path;
        }
        promise.addResult(saved);
        promise.finish();
    });
}

bool AppController::captureScreenRegionTo(int x, int y, int width, int height,
                                          const QString &outputPath) const
{
    if (width < 64 || height < 64 || width > 16384 || height > 16384) return false;
    const QFileInfo output(outputPath);
    if (!output.isAbsolute() || output.suffix().compare(u"jpg"_s, Qt::CaseInsensitive) != 0
            || !output.completeBaseName().endsWith(u"-thumb"_s)) {
        return false;
    }
    const auto recordingsPath = mediaRecordingsDirectory();
    if (recordingsPath.isEmpty() || !QDir().mkpath(recordingsPath)
            || QDir::cleanPath(output.absolutePath()) != QDir::cleanPath(recordingsPath)) {
        return false;
    }

    const QRect requested(x, y, width, height);
    auto *screen = QGuiApplication::screenAt(requested.center());
    if (!screen) screen = QGuiApplication::primaryScreen();
    if (!screen) return false;
    const auto captured = requested.intersected(screen->geometry());
    if (captured.width() < 64 || captured.height() < 64) return false;
    const auto local = captured.translated(-screen->geometry().topLeft());
    const auto image = screen->grabWindow(0, local.x(), local.y(), local.width(), local.height());
    if (image.isNull()) return false;

    QSaveFile file(output.absoluteFilePath());
    if (!file.open(QIODevice::WriteOnly) || !image.save(&file, "JPG", 88) || !file.commit()) {
        file.cancelWriting();
        return false;
    }
    return true;
}

bool AppController::ensureDirectLaunchAssociation() const
{
#ifdef Q_OS_WIN
    const auto executable = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
    if (executable.isEmpty()) return false;
    QSettings protocol(u"HKEY_CURRENT_USER\\Software\\Classes\\opennow"_s,
                       QSettings::NativeFormat);
    protocol.setValue(u"."_s, u"URL:OpenNOW Protocol"_s);
    protocol.setValue(u"URL Protocol"_s, QString());
    protocol.setValue(u"DefaultIcon/."_s, u"\"%1\",0"_s.arg(executable));
    protocol.setValue(u"shell/open/command/."_s, u"\"%1\" \"%2\""_s.arg(executable, u"%1"_s));
    protocol.sync();
    return protocol.status() == QSettings::NoError;
#else
    return true;
#endif
}

void AppController::requestWindowAttention(QWindow *window) const
{
    if (window && !window->isActive()
        && QGuiApplication::applicationState() != Qt::ApplicationActive)
        window->alert(5000);
}

void AppController::restoreWindowGeometry(QWindow *window, const QRect &saved,
                                          bool hasPosition) const
{
    if (!window || saved.isEmpty()) return;
    QList<QRect> screens;
    for (const auto *screen : QGuiApplication::screens())
        screens.append(screen->availableGeometry());
    const auto *current = window->screen() ? window->screen() : QGuiApplication::primaryScreen();
    if (window->windowStates() == Qt::WindowMaximized) window->showNormal();
    window->setGeometry(restorableWindowGeometry(
        saved, hasPosition, window->frameMargins(),
        current ? current->availableGeometry() : QRect{}, screens));
}

QRect AppController::restorableWindowGeometry(const QRect &saved, bool hasPosition,
                                              const QMargins &frame,
                                              const QRect &fallbackScreen,
                                              const QList<QRect> &screens)
{
    constexpr int minimumGrabWidth = 96;
    constexpr int minimumGrabHeight = 16;
    if (hasPosition) {
        const auto outer = saved.marginsAdded(frame);
        const QRect titleBar(outer.left(), outer.top(), outer.width(),
                             std::max(frame.top(), minimumGrabHeight));
        for (const auto &screen : screens) {
            const auto visible = titleBar.intersected(screen);
            if (visible.width() >= minimumGrabWidth && visible.height() >= minimumGrabHeight)
                return saved;
        }
    }
    if (fallbackScreen.isEmpty()) return saved;
    const auto size = saved.size().boundedTo(QSize(
        fallbackScreen.width() - frame.left() - frame.right(),
        fallbackScreen.height() - frame.top() - frame.bottom()));
    const auto outerWidth = size.width() + frame.left() + frame.right();
    const auto outerHeight = size.height() + frame.top() + frame.bottom();
    return QRect(QPoint(fallbackScreen.left() + std::max(0, (fallbackScreen.width() - outerWidth) / 2)
                            + frame.left(),
                        fallbackScreen.top() + std::max(0, (fallbackScreen.height() - outerHeight) / 2)
                            + frame.top()),
                 size);
}

void AppController::activateWindow()
{
    emit activationRequested();
}

void AppController::quitApplication()
{
    emit applicationExitCommitted();
    QCoreApplication::quit();
}

void AppController::restartApplication()
{
    emit applicationExitCommitted();
    emit restartRequested();
}

bool AppController::handleArguments(const QStringList &arguments)
{
    static const QStringList appIdFlags{u"--launch-app-id"_s, u"--app-id"_s};
    static const QStringList titleFlags{
        u"--launch-title"_s,
        u"--launch-game"_s,
        u"--game-title"_s,
        u"--game"_s,
    };
    QString appId;
    QString title;
    QString claimSessionId;
    QString claimRegion;
    QString claimAppId;
    QString claimTitle;
    bool autoAntiAfk = false;
    for (qsizetype index = 0; index < arguments.size(); ++index) {
        const auto argument = arguments.at(index);
        const QUrl directLaunchUrl(argument);
        if (directLaunchUrl.isValid() && directLaunchUrl.scheme() == u"opennow"_s
                && directLaunchUrl.host() == u"launch"_s) {
            const QUrlQuery query(directLaunchUrl);
            auto urlAppId = query.queryItemValue(u"appId"_s).trimmed();
            if (urlAppId.isEmpty()) {
                auto path = directLaunchUrl.path();
                if (path.startsWith(u'/')) path.removeFirst();
                urlAppId = path.section(u'/', 0, 0).trimmed();
            }
            bool numeric = false;
            urlAppId.toULongLong(&numeric);
            if (numeric) appId = urlAppId;
            const auto urlTitle = query.queryItemValue(u"title"_s).trimmed();
            if (!urlTitle.isEmpty()) title = urlTitle;
            continue;
        }
        const auto separator = argument.indexOf(u'=');
        const auto flag = separator < 0 ? argument : argument.first(separator);
        if (flag == u"--auto-anti-afk"_s) {
            autoAntiAfk = (separator < 0)
                || (argument.sliced(separator + 1).compare(u"false"_s, Qt::CaseInsensitive) != 0);
            continue;
        }
        auto value = separator < 0
            ? (index + 1 < arguments.size() && !arguments.at(index + 1).startsWith(u"--"_s)
                   ? arguments.at(index + 1)
                   : QString{})
            : argument.sliced(separator + 1);
        value = value.trimmed();
        if (value.size() >= 2
                && ((value.front() == u'"' && value.back() == u'"')
                    || (value.front() == u'\'' && value.back() == u'\''))) {
            value = value.sliced(1, value.size() - 2).trimmed();
        }
        if (appIdFlags.contains(flag)) {
            bool numeric = false;
            value.toULongLong(&numeric);
            if (numeric) appId = value;
        } else if (titleFlags.contains(flag) && !value.isEmpty()) {
            title = value;
        } else if (flag == u"--claim-session-id"_s && !value.isEmpty()) {
            claimSessionId = value;
        } else if (flag == u"--claim-region"_s && !value.isEmpty()) {
            claimRegion = value;
        } else if (flag == u"--claim-app-id"_s) {
            bool numeric = false;
            value.toULongLong(&numeric);
            if (numeric) claimAppId = value;
        } else if (flag == u"--claim-title"_s && !value.isEmpty()) {
            claimTitle = value;
        }
    }
    bool handled = false;
    if (!appId.isEmpty() || !title.isEmpty()) {
        if (autoAntiAfk)
            emit directLaunchAutoAntiAfkRequested();
        emit directLaunchRequested(appId, title);
        handled = true;
    }
    if (!claimSessionId.isEmpty()) {
        emit autoClaimRequested(claimSessionId, claimRegion, claimAppId, claimTitle, autoAntiAfk);
        handled = true;
    }
    return handled;
}

void AppController::setReducedMotion(bool reducedMotion)
{
    if (m_reducedMotion == reducedMotion) {
        return;
    }
    m_reducedMotion = reducedMotion;
    emit reducedMotionChanged();
}

void AppController::setControllerCount(int count)
{
    const auto safeCount = std::max(0, count);
    if (m_controllerCount == safeCount) {
        return;
    }
    m_controllerCount = safeCount;
    emit controllerCountChanged();
}

void AppController::setInputMode(const QString &mode)
{
    if (mode != u"controller"_s && mode != u"keyboard"_s && mode != u"pointer"_s) return;
    if (m_inputMode == mode) return;
    m_inputMode = mode;
    emit inputModeChanged();
}

const QStringList &AppController::routes()
{
    static const QStringList value{
        u"home"_s,
        u"library"_s,
        u"store"_s,
        u"friends"_s,
        u"theme-store"_s,
        u"controllers"_s,
        u"settings"_s,
        u"settings-account"_s,
        u"settings-streaming"_s,
        u"settings-audio"_s,
        u"settings-console"_s,
        u"settings-shortcuts"_s,
        u"settings-video"_s,
        u"settings-video-dropdown"_s,
        u"settings-input"_s,
        u"settings-network"_s,
        u"settings-themes"_s,
        u"settings-advanced"_s,
        u"settings-advanced-dropdown"_s,
        u"settings-updates"_s,
        u"game-detail"_s,
        u"game-detail-platform-dropdown"_s,
        u"sign-in"_s,
        u"joining"_s,
        u"inserting"_s,
        u"stream"_s,
        u"accounts"_s,
        u"profile-pin"_s,
        u"game-accounts"_s,
        u"persistent-storage"_s,
        u"media"_s,
        u"diagnostics"_s,
        u"updates"_s,
        u"feedback"_s,
    };
    return value;
}

const QStringList &AppController::primaryRoutes()
{
    static const QStringList value{
        u"home"_s,
        u"library"_s,
        u"store"_s,
        u"friends"_s,
        u"settings"_s,
    };
    return value;
}

const QStringList &AppController::overlays()
{
    static const QStringList value{
        u"application-quit-confirm"_s,
        u"account-switch-confirm"_s,
        u"friends"_s,
        u"friend-actions"_s,
        u"quick-settings"_s,
        u"session-conflict"_s,
        u"session-report"_s,
        u"queue-ad"_s,
        u"desktop-stream-menu"_s,
        u"desktop-stream-exit-confirm"_s,
        u"desktop-stream-stats"_s,
        u"desktop-stream-stats-expanded"_s,
        u"stream-stats"_s,
        u"stream-stats-expanded"_s,
        u"guide-session"_s,
        u"guide-controls"_s,
        u"guide-media"_s,
        u"guide-shortcuts"_s,
    };
    return value;
}


namespace {

QString sanitizeParallelAccountKey(const QString &raw)
{
    QString out;
    out.reserve(raw.size());
    for (const QChar ch : raw.trimmed()) {
        if (ch.isLetterOrNumber() || ch == u'_' || ch == u'-')
            out.append(ch.toLower());
        else if (ch == u' ' || ch == u'.' || ch == u'@')
            out.append(u'_');
    }
    if (out.isEmpty())
        out = u"slot"_s;
    return out.left(48);
}

QString primaryCoreDataDir()
{
    const QString envBase = qEnvironmentVariable("OPENNOW_DATA_DIR").trimmed();
    if (!envBase.isEmpty()) {
        QDir dir(QDir::cleanPath(envBase));
        QDir parent(dir.filePath(u".."_s));
        parent.makeAbsolute();
        if (parent.dirName() == u"parallel-accounts"_s && parent.cdUp())
            return QDir::cleanPath(parent.path());
        return QDir::cleanPath(envBase);
    }
#ifdef Q_OS_WIN
    const QString roaming = qEnvironmentVariable("APPDATA").trimmed();
    if (!roaming.isEmpty())
        return QDir(roaming).filePath(u"OpenNOW"_s);
#endif
#ifdef Q_OS_MACOS
    QString base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
#else
    QString base = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
#endif
    if (base.isEmpty())
        base = QDir::homePath() + u"/.config"_s;
    return QDir(base).filePath(u"OpenNOW"_s);
}

QString parallelAccountDataDir(const QString &sanitizedKey)
{
    return QDir(primaryCoreDataDir()).filePath(u"parallel-accounts/"_s + sanitizedKey);
}

void ensureParallelSettings(const QString &parentDataDir, const QString &dataDir)
{
    QDir().mkpath(dataDir);
    const QString settingsPath = QDir(dataDir).filePath(u"settings.json"_s);
    QJsonObject obj;
    QFile readFile(settingsPath);
    if (!readFile.exists() && !parentDataDir.isEmpty()) {
        QFile parentFile(QDir(parentDataDir).filePath(u"settings.json"_s));
        if (parentFile.open(QIODevice::ReadOnly)) {
            const auto doc = QJsonDocument::fromJson(parentFile.readAll());
            if (doc.isObject())
                obj = doc.object();
            parentFile.close();
        }
    } else if (readFile.open(QIODevice::ReadOnly)) {
        const auto doc = QJsonDocument::fromJson(readFile.readAll());
        if (doc.isObject())
            obj = doc.object();
        readFile.close();
    }
    if (!obj.contains(u"muteWhenOutOfFocus"_s))
        obj.insert(u"muteWhenOutOfFocus"_s, true);
    if (!obj.contains(u"startAsLastUsedAccount"_s))
        obj.insert(u"startAsLastUsedAccount"_s, true);
    if (!obj.contains(u"sessionCounterEnabled"_s))
        obj.insert(u"sessionCounterEnabled"_s, true);
    if (!obj.contains(u"showAntiAfkIndicator"_s))
        obj.insert(u"showAntiAfkIndicator"_s, true);
    obj.insert(u"onboardingCompleted"_s, true);

    QSaveFile saveFile(settingsPath);
    if (saveFile.open(QIODevice::WriteOnly)) {
        saveFile.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
        saveFile.commit();
    }
}

void syncParallelAccountCredentials(const QString &parentDataDir,
                                    const QString &parallelDataDir,
                                    const QString &targetAccountId)
{
    if (parentDataDir.isEmpty() || parallelDataDir.isEmpty() || parentDataDir == parallelDataDir)
        return;
    QDir().mkpath(parallelDataDir);

    const QString srcIdentity = QDir(parentDataDir).filePath(u"device-identity.json"_s);
    const QString dstIdentity = QDir(parallelDataDir).filePath(u"device-identity.json"_s);
    if (QFileInfo::exists(srcIdentity) && !QFileInfo::exists(dstIdentity))
        QFile::copy(srcIdentity, dstIdentity);

    for (const QString &sub : {u"secure-sessions"_s, u"fallback-sessions"_s}) {
        const QDir srcDir(QDir(parentDataDir).filePath(sub));
        if (!srcDir.exists())
            continue;
        const QDir dstDir(QDir(parallelDataDir).filePath(sub));
        QDir().mkpath(dstDir.path());
        const auto entries = srcDir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot);
        for (const QFileInfo &entry : entries) {
            const QString dstFile = dstDir.filePath(entry.fileName());
            const QFileInfo dstInfo(dstFile);
            if (!dstInfo.exists()
                    || dstInfo.size() != entry.size()
                    || dstInfo.lastModified() < entry.lastModified()) {
                if (dstInfo.exists())
                    QFile::remove(dstFile);
                QFile::copy(entry.filePath(), dstFile);
            }
        }
    }

    const QString srcAccounts = QDir(parentDataDir).filePath(u"accounts.json"_s);
    QFile accountsFile(srcAccounts);
    if (!accountsFile.open(QIODevice::ReadOnly))
        return;
    const auto doc = QJsonDocument::fromJson(accountsFile.readAll());
    accountsFile.close();
    if (!doc.isObject())
        return;

    QJsonObject obj = doc.object();
    const QString trimmedTarget = targetAccountId.trimmed();
    if (!trimmedTarget.isEmpty()) {
        const QJsonArray accounts = obj.value(u"accounts"_s).toArray();
        for (const QJsonValue &val : accounts) {
            const QJsonObject acc = val.toObject();
            const QString uid = acc.value(u"userId"_s).toString();
            const QString display = acc.value(u"displayName"_s).toString();
            if (uid == trimmedTarget || (!display.isEmpty() && display == trimmedTarget)) {
                obj.insert(u"activeUserId"_s, uid);
                break;
            }
        }
    }

    QSaveFile saveAccounts(QDir(parallelDataDir).filePath(u"accounts.json"_s));
    if (saveAccounts.open(QIODevice::WriteOnly)) {
        saveAccounts.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
        saveAccounts.commit();
    }
}

#ifdef Q_OS_WIN
struct PidWindowSearch {
    DWORD pid = 0;
    HWND hwnd = nullptr;
};

BOOL CALLBACK enumWindowsByPidProc(HWND hwnd, LPARAM lParam)
{
    auto *ctx = reinterpret_cast<PidWindowSearch *>(lParam);
    if (!ctx || !IsWindowVisible(hwnd))
        return TRUE;
    DWORD winPid = 0;
    GetWindowThreadProcessId(hwnd, &winPid);
    if (winPid == ctx->pid && GetWindow(hwnd, GW_OWNER) == nullptr) {
        ctx->hwnd = hwnd;
        return FALSE;
    }
    return TRUE;
}

bool isWindowsPidAlive(qint64 pid)
{
    if (pid <= 0)
        return false;
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!handle)
        return false;
    DWORD exitCode = 0;
    const bool alive = GetExitCodeProcess(handle, &exitCode) && exitCode == STILL_ACTIVE;
    CloseHandle(handle);
    return alive;
}

bool focusWindowsPid(qint64 pid)
{
    if (pid <= 0)
        return false;
    PidWindowSearch ctx;
    ctx.pid = static_cast<DWORD>(pid);
    EnumWindows(enumWindowsByPidProc, reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.hwnd)
        return false;
    if (IsIconic(ctx.hwnd))
        ShowWindow(ctx.hwnd, SW_RESTORE);
    else
        ShowWindow(ctx.hwnd, SW_SHOW);
    AllowSetForegroundWindow(ASFW_ANY);
    SetForegroundWindow(ctx.hwnd);
    BringWindowToTop(ctx.hwnd);
    return true;
}

bool terminateWindowsPid(qint64 pid)
{
    if (pid <= 0)
        return false;
    HANDLE handle = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
    if (!handle)
        return false;
    const bool ok = TerminateProcess(handle, 0) != 0;
    CloseHandle(handle);
    return ok;
}
#endif

} // namespace

bool AppController::isParallelAccountRunning(const QString &accountKey) const
{
    const QString key = sanitizeParallelAccountKey(accountKey);
    const qint64 pid = m_parallelPids.value(key, 0);
    if (pid <= 0)
        return false;
#ifdef Q_OS_WIN
    if (!isWindowsPidAlive(pid)) {
        m_parallelPids.remove(key);
        return false;
    }
    return true;
#else
    return true;
#endif
}

bool AppController::launchOrFocusParallelAccount(const QString &accountKey)
{
    return launchOrFocusParallelAccountWithSession(accountKey, {}, {}, {}, {}, false);
}

bool AppController::launchOrFocusParallelAccountWithSession(const QString &accountKey,
                                                          const QString &sessionId,
                                                          const QString &region,
                                                          const QString &appId,
                                                          const QString &gameTitle,
                                                          bool autoAntiAfk)
{
    const QString key = sanitizeParallelAccountKey(accountKey);
    const QString trimmedSessionId = sessionId.trimmed();
    const QString trimmedAppId = appId.trimmed();
    const QString trimmedTitle = gameTitle.trimmed();
    const QString parentDataDir = primaryCoreDataDir();
    const QString dataDir = parallelAccountDataDir(key);

    if (trimmedSessionId.isEmpty() && trimmedAppId.isEmpty() && isParallelAccountRunning(key)) {
#ifdef Q_OS_WIN
        return focusWindowsPid(m_parallelPids.value(key, 0));
#else
        return true;
#endif
    }

    ensureParallelSettings(parentDataDir, dataDir);
    syncParallelAccountCredentials(parentDataDir, dataDir, accountKey);

    QStringList args;
    if (!trimmedSessionId.isEmpty()) {
        args << (u"--claim-session-id="_s + trimmedSessionId);
        if (!region.trimmed().isEmpty())
            args << (u"--claim-region="_s + region.trimmed());
        if (!trimmedAppId.isEmpty())
            args << (u"--claim-app-id="_s + trimmedAppId);
        if (!trimmedTitle.isEmpty())
            args << (u"--claim-title="_s + trimmedTitle);
        if (autoAntiAfk)
            args << u"--auto-anti-afk"_s;
    } else if (!trimmedAppId.isEmpty()) {
        args << (u"--launch-app-id="_s + trimmedAppId);
        if (!trimmedTitle.isEmpty())
            args << (u"--launch-title="_s + trimmedTitle);
        if (autoAntiAfk)
            args << u"--auto-anti-afk"_s;
    }

    QProcess process;
    process.setProgram(QCoreApplication::applicationFilePath());
    process.setArguments(args);
    process.setWorkingDirectory(QCoreApplication::applicationDirPath());
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(u"OPENNOW_DATA_DIR"_s, dataDir);
    process.setProcessEnvironment(env);

    qint64 pid = 0;
    if (!process.startDetached(&pid) || pid <= 0)
        return false;
    if (!isParallelAccountRunning(key))
        m_parallelPids.insert(key, pid);
    return true;
}

bool AppController::closeParallelAccount(const QString &accountKey)
{
    const QString key = sanitizeParallelAccountKey(accountKey);
    const qint64 pid = m_parallelPids.take(key);
    if (pid <= 0)
        return false;
#ifdef Q_OS_WIN
    return terminateWindowsPid(pid);
#else
    return false;
#endif
}
