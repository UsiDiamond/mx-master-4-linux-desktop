#include <QCommandLineParser>
#include <QDBusConnection>
#include <QGuiApplication>
#include <QIcon>
#include <QLoggingCategory>
#include <QPainter>
#include <QPixmap>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickImageProvider>
#include <QQuickView>
#include <QQuickWindow>
#include <QScreen>
#include <QSettings>
#include <QTimer>
#include <QtGlobal>

#include "DaemonHaptics.h"
#include "MenuConfig.h"
#include "MprisController.h"
#include "OverlayService.h"
#include "PlatformWindow.h"
#include "RadialController.h"

Q_LOGGING_CATEGORY(lcMain, "mx4.main")

using namespace mx4;

namespace {

constexpr int kOverlaySize = 520;  // square content size for the radial ring
constexpr int kMediaWidth = 600;   // media-controls panel window size
constexpr int kMediaHeight = 264;

// Serves freedesktop theme icons to QML as "image://theme/<icon-name>".
// Falls back to a transparent pixmap when the icon is absent, so QML never
// shows a broken-image box and never crashes.
class ThemeIconProvider : public QQuickImageProvider
{
public:
    ThemeIconProvider()
        : QQuickImageProvider(QQuickImageProvider::Pixmap) {}

    QPixmap requestPixmap(const QString &id, QSize *size,
                          const QSize &requestedSize) override
    {
        const int dim = requestedSize.width() > 0 ? requestedSize.width() : 48;
        QIcon icon = QIcon::fromTheme(id);
        QPixmap pm = icon.isNull() ? QPixmap() : icon.pixmap(QSize(dim, dim));
        if (pm.isNull()) {
            pm = QPixmap(dim, dim);
            pm.fill(Qt::transparent);
        }
        if (size) {
            *size = pm.size();
        }
        return pm;
    }
};

// Overlay look, from [radial] in config.ini:
//   opacity              = 20..100     fill opacity of the ring in percent
//                                      (100 = solid; floor keeps it visible;
//                                      default 82 = the original translucent look)
//   icons_follow_opacity = true|false  icons/labels fade with the ring, or
//                                      stay fully opaque
//   backdrop             = true|false  dim square behind the ring / media panel
// Read on every show so edits apply without restarting the overlay.
constexpr int kMinRingOpacityPct = 20;
constexpr int kDefaultRingOpacityPct = 82;

bool iniBool(const QSettings &ini, const QString &key, bool fallback)
{
    const QString s = ini.value(key).toString().trimmed().toLower();
    if (s.isEmpty()) {
        return fallback;
    }
    if (s == QLatin1String("false") || s == QLatin1String("0")
        || s == QLatin1String("no") || s == QLatin1String("off")) {
        return false;
    }
    return true;
}

void applyAppearance(QQuickView *view)
{
    const QSettings ini(MenuConfig::configPath(), QSettings::IniFormat);
    bool ok = false;
    int pct = ini.value(QStringLiteral("radial/opacity"), kDefaultRingOpacityPct)
                  .toInt(&ok);
    pct = ok ? qBound(kMinRingOpacityPct, pct, 100) : kDefaultRingOpacityPct;
    QQmlContext *ctx = view->rootContext();
    ctx->setContextProperty(QStringLiteral("ringOpacity"), pct / 100.0);
    ctx->setContextProperty(
        QStringLiteral("iconsFollowOpacity"),
        iniBool(ini, QStringLiteral("radial/icons_follow_opacity"), true));
    ctx->setContextProperty(
        QStringLiteral("showBackdrop"),
        iniBool(ini, QStringLiteral("radial/backdrop"), true));
}

// Build (or rebuild) the QQuickView for a fresh menu show. Returns a raw
// pointer owned by the QObject tree (parented to app).
QQuickView *makeView(QGuiApplication &app,
                     RadialController *controller,
                     PlatformWindow *platform)
{
    // QQuickView's parent must be a QWindow; we manage its lifetime explicitly
    // via deleteLater() on hide, so it takes no parent here (no leak).
    Q_UNUSED(app);
    auto *view = new QQuickView();
    view->setResizeMode(QQuickView::SizeRootObjectToView);
    view->resize(kOverlaySize, kOverlaySize);

    // Engine takes ownership of the provider.
    view->engine()->addImageProvider(QStringLiteral("theme"),
                                     new ThemeIconProvider);

    view->rootContext()->setContextProperty(QStringLiteral("Radial"),
                                             controller);
    applyAppearance(view);

    // Backend-appropriate frameless/translucent/top-most setup BEFORE loading
    // the QML so the surface role is set before first map.
    platform->configure(view, QSize(kOverlaySize, kOverlaySize));

    view->setSource(QUrl(QStringLiteral("qrc:/qml/RadialMenu.qml")));
    if (view->status() == QQuickView::Error) {
        const auto errs = view->errors();
        for (const auto &e : errs) {
            qCCritical(lcMain) << "QML error:" << e.toString();
        }
    }
    return view;
}

} // namespace

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("mx4-radial"));
    app.setOrganizationName(QStringLiteral("usidiamond"));
    app.setApplicationVersion(QStringLiteral("0.1.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("MX Master 4 radial menu overlay"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption demoOpt(
        QStringList{QStringLiteral("demo")},
        QStringLiteral("Show the menu immediately and quit on dismiss "
                       "(standalone, no daemon needed)."));
    QCommandLineOption menuOpt(
        QStringList{QStringLiteral("menu")},
        QStringLiteral("Menu id to show (default 'default')."),
        QStringLiteral("id"), QStringLiteral("default"));
    parser.addOption(demoOpt);
    parser.addOption(menuOpt);
    parser.process(app);

    const bool demo = parser.isSet(demoOpt);
    const QString cliMenuId = parser.value(menuOpt);

    // --- core objects (all parented to app -> no leaks) -------------------
    auto *haptics = new DaemonHaptics(&app);
    auto *controller = new RadialController(haptics, &app);
    auto *platform = new PlatformWindow(&app);
    auto *mpris = new MprisController(&app); // backs the press-and-hold panel

    // The currently-shown view (recreated per Show so the surface role is fresh
    // on Wayland). nullptr when hidden.
    QQuickView *view = nullptr;

    // Helper to hide & destroy the current view (and stop the media poll).
    auto hideView = [&view, mpris]() {
        if (view) {
            view->hide();
            view->deleteLater();
            view = nullptr;
        }
        mpris->suspend();
    };

    // Helper to (re)show the menu for a given menu id (selects the config
    // section; empty/"default" -> [radial]).
    auto showView = [&](const QString &menuId) {
        if (view) {
            hideView();
        }
        // Reload config each show so live edits land without a restart. The
        // menu id selects the [radial:<id>] section (falls back to [radial]).
        MenuConfig fresh(menuId.isEmpty() ? QStringLiteral("default") : menuId);
        controller->setMenu(fresh);
        view = makeView(app, controller, platform);
        // Position (and bind to the cursor's screen) BEFORE show: an X11 WM maps
        // a Qt::Tool window at its own default first, and a post-map move is
        // unreliable / can leave the ring on the primary monitor. Placing it
        // pre-map lands it on the monitor the pointer is on.
        platform->positionForShow(view, QSize(kOverlaySize, kOverlaySize));
        view->show();
        view->requestActivate();
    };

    // Helper to (re)show the MPRIS media-controls panel (the hold target).
    auto showMediaView = [&]() {
        if (view) {
            hideView();
        }
        mpris->refresh(); // re-scan players + read metadata before drawing
        auto *v = new QQuickView();
        v->setResizeMode(QQuickView::SizeRootObjectToView);
        v->resize(kMediaWidth, kMediaHeight);
        v->engine()->addImageProvider(QStringLiteral("theme"),
                                       new ThemeIconProvider);
        v->rootContext()->setContextProperty(QStringLiteral("Media"), mpris);
        applyAppearance(v);
        platform->configure(v, QSize(kMediaWidth, kMediaHeight));
        v->setSource(QUrl(QStringLiteral("qrc:/qml/MediaPanel.qml")));
        if (v->status() == QQuickView::Error) {
            for (const auto &e : v->errors()) {
                qCCritical(lcMain) << "QML error:" << e.toString();
            }
        }
        view = v;
        platform->positionForShow(view, QSize(kMediaWidth, kMediaHeight));
        view->show();
        view->requestActivate();
    };

    // The overlay's D-Bus service (created below in non-demo mode). Declared
    // here so the dismiss wiring can notify it when the ring closes.
    OverlayService *service = nullptr;

    // controller -> dismiss wiring (Escape / commit / outside click).
    QObject::connect(controller, &RadialController::dismissRequested,
                     &app, [&]() {
        hideView();
        if (service) {
            service->notifyDismissed(); // tell the daemon the overlay closed
        }
        if (demo) {
            QTimer::singleShot(120, &app, &QGuiApplication::quit);
        }
    });

    // media panel -> same dismiss path (Escape / click-outside / close button).
    QObject::connect(mpris, &MprisController::dismissRequested,
                     &app, [&]() {
        hideView();
        if (service) {
            service->notifyDismissed();
        }
        if (demo) {
            QTimer::singleShot(120, &app, &QGuiApplication::quit);
        }
    });

    // --- D-Bus Overlay service (skipped in demo for standalone runnability) -
    if (!demo) {
        service = new OverlayService(&app);

        QObject::connect(service, &OverlayService::showRequested,
                         &app, [&](const QString &menuId) {
                             // An empty menu id from the bus falls back to the
                             // CLI default (--menu), then to [radial].
                             showView(menuId.isEmpty() ? cliMenuId : menuId);
                         });
        QObject::connect(service, &OverlayService::showMediaRequested,
                         &app, [&]() { showMediaView(); });
        QObject::connect(service, &OverlayService::hideRequested,
                         &app, [&]() {
                             hideView();
                             service->notifyDismissed();
                         });

        // Flick (thumb-slide) ring: open the ring in flick mode, then let the
        // daemon steer the highlight by direction and commit it on release.
        QObject::connect(service, &OverlayService::showFlickRequested,
                         &app, [&](const QString &menuId) {
                             showView(menuId.isEmpty() ? cliMenuId : menuId);
                             controller->beginFlick();
                         });
        QObject::connect(service, &OverlayService::flickVectorChanged,
                         controller, &RadialController::setFlickVector);
        QObject::connect(service, &OverlayService::flickCommitRequested,
                         controller, &RadialController::commitFlick);
        // Seek-scrub on the media panel (the hold target): a horizontal slide
        // previews a seek; release commits it.
        QObject::connect(service, &OverlayService::scrubRequested,
                         mpris, &MprisController::scrubBy);
        QObject::connect(service, &OverlayService::scrubCommitRequested,
                         mpris, &MprisController::commitScrub);

        // Programmatic Commit/Activate: ensure the menu is loaded (show it if
        // hidden, so the controller holds the right segments), then drive the
        // SAME commit path a user release would. The commit emits dismissed,
        // which tears the view down — full show->commit->launch, no tap needed.
        // These are plain handlers (not signals), so QtDBus never tries to relay
        // them and there is no spurious "pointers not supported" warning.
        service->setCommitHandler([&](const QString &actionId) -> bool {
            if (!view) {
                showView(cliMenuId);
            }
            return controller->commitById(actionId);
        });
        service->setActivateHandler([&](int index) -> bool {
            if (!view) {
                showView(cliMenuId);
            }
            return controller->commitByIndex(index);
        });

        // Bridge the controller's choice out over the bus.
        QObject::connect(controller, &RadialController::actionChosen,
                         service, &OverlayService::ActionChosen);

        QDBusConnection bus = QDBusConnection::sessionBus();
        if (!bus.isConnected()) {
            qCWarning(lcMain) << "no session bus; running headless idle";
        } else {
            if (!bus.registerObject(
                    QString::fromLatin1(OverlayService::objectPath()),
                    service,
                    QDBusConnection::ExportScriptableContents)) {
                qCWarning(lcMain) << "failed to register D-Bus object"
                                  << OverlayService::objectPath();
            }
            if (!bus.registerService(
                    QString::fromLatin1(OverlayService::busName()))) {
                // We own a name distinct from the daemon's, so a failure here
                // means another overlay instance is already running. The object
                // is still exported on this connection; log & continue.
                qCWarning(lcMain) << "could not own bus name"
                                  << OverlayService::busName()
                                  << "(another overlay running?); object still"
                                  << "exported";
            } else {
                qCInfo(lcMain) << "registered" << OverlayService::busName()
                               << "waiting for Show()";
            }
        }
    }

    // --- run --------------------------------------------------------------
    if (demo) {
        // Show immediately. A safety timer auto-dismisses so the process never
        // hangs forever in a headless CI even if no input arrives.
        showView(cliMenuId);
        QTimer::singleShot(15000, &app, [&]() {
            qCInfo(lcMain) << "demo safety timeout; dismissing";
            controller->cancel();
        });
    }

    return app.exec();
}
