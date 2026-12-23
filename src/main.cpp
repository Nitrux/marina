// SPDX-License-Identifier: BSD-3-Clause
// Copyright 2026 Nitrux Latinoamericana S.C. <hello@nxos.org>

#include <QDate>
#include <QDir>
#include <QGuiApplication>
#include <QHash>
#include <QIcon>
#include <QLoggingCategory>
#include <QLockFile>
#include <QMargins>
#include <QPointer>
#include <QRectF>
#include <QRegion>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlError>
#include <QScreen>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QTimer>
#include <QVariant>
#include <QWindow>

#include <algorithm>
#include <utility>

#include <KAboutData>
#include <KLocalizedQmlContext>
#include <KLocalizedString>

#include <LayerShellQt/Window>
#include <MauiKit4/Core/mauiapp.h>

#include "controllers/dockmodel.h"
#include "controllers/globalshortcuts.h"
#include "controllers/windowpreview.h"

namespace
{
class LayerShellHelper final : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE void configureQtPopupAnchor(QWindow *window, int dockX, int dockY)
    {
        if (!window)
            return;

        // The marker is already mapped into the parent surface's coordinates.
        window->setProperty("_q_waylandPopupAnchorRect", QRect(dockX, dockY, 1, 1));
        window->setProperty("_q_waylandPopupAnchor",
                            QVariant::fromValue(Qt::Edges(Qt::TopEdge | Qt::LeftEdge)));
        window->setProperty("_q_waylandPopupGravity",
                            QVariant::fromValue(Qt::Edges(Qt::BottomEdge | Qt::RightEdge)));
    }
};

class AutoHideInputController final : public QObject
{
    Q_OBJECT

public:
    explicit AutoHideInputController(QObject *parent = nullptr)
        : QObject(parent)
    {
    }

    Q_INVOKABLE void setInputRegion(QObject *windowObject, bool hidden, const QRectF &dockGeometry)
    {
        auto *window = qobject_cast<QWindow *>(windowObject);
        if (!window)
            return;

        QRect inputRect = dockGeometry.toAlignedRect().intersected(
            QRect(QPoint(0, 0), window->size()));
        if (hidden)
        {
            constexpr int revealStrip = 3;
            inputRect.setTop(qMax(inputRect.top(), inputRect.bottom() - revealStrip + 1));
        }
        window->setMask(QRegion(inputRect));
    }

};

bool isUsableScreen(const QScreen *screen)
{
    // Qt creates an unnamed placeholder QScreen while Wayland has no outputs.
    // A layer surface created for it cannot be associated with a wl_output.
    return screen && !screen->name().isEmpty();
}

bool hasUsableScreen()
{
    const QList<QScreen *> screens = QGuiApplication::screens();
    return std::any_of(screens.cbegin(), screens.cend(),
                       [](const QScreen *screen) { return isUsableScreen(screen); });
}

void configureLayerShellWindow(QWindow *window, DockModel *model, bool activeScreen)
{
    if (!window || !model)
        return;

    auto *layerWindow = LayerShellQt::Window::get(window);
    if (!layerWindow)
        return;

    layerWindow->setScope(QStringLiteral("org.nitrux.marina"));
    layerWindow->setKeyboardInteractivity(
        LayerShellQt::Window::KeyboardInteractivityNone);
    layerWindow->setWantsToBeOnActiveScreen(activeScreen);
    if (!activeScreen && window->screen())
        layerWindow->setScreen(window->screen());

    LayerShellQt::Window::Anchors anchors;
    anchors |= LayerShellQt::Window::AnchorBottom;
    layerWindow->setAnchors(anchors);
    const auto updateGeometry = [window, layerWindow, model]() {
        layerWindow->setLayer(model->showAboveFullscreen()
                                  ? LayerShellQt::Window::LayerOverlay
                                  : LayerShellQt::Window::LayerTop);
        // Layer-shell includes the anchored bottom margin in the reserved area.
        layerWindow->setExclusiveZone(
            model->autoHide() ? 0 : model->dockHeight());
        // Keep the layer-shell origin fixed while the auto-hide animation changes
        // the surface height. Deriving the margin from the intermediate height
        // makes the surface jump between two origins on every animation frame.
        const int bottomMargin = model->autoHide() ? 0 : model->edgeMargin();
        layerWindow->setMargins(QMargins(0, 0, 0, bottomMargin));
        layerWindow->setDesiredSize(window->size());
    };
    updateGeometry();

    QObject::connect(window, &QWindow::widthChanged, window, updateGeometry);
    QObject::connect(window, &QWindow::heightChanged, window, updateGeometry);
    QObject::connect(model, &DockModel::dockHeightChanged, window, updateGeometry);
    QObject::connect(model, &DockModel::edgeMarginChanged, window, updateGeometry);
    QObject::connect(model, &DockModel::autoHideChanged, window, updateGeometry);
    QObject::connect(model,
                     &DockModel::showAboveFullscreenChanged,
                     window,
                     updateGeometry);
}
}

int main(int argc, char *argv[])
{
    KLocalizedString::setApplicationDomain("marina");

    QSurfaceFormat format;
    format.setAlphaBufferSize(8);
    QSurfaceFormat::setDefaultFormat(format);
    QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false\nmarina.shortcuts.debug=true"));
    QGuiApplication application(argc, argv);
    application.setQuitOnLastWindowClosed(false);
    application.setApplicationName(QStringLiteral("marina"));
    application.setApplicationDisplayName(QStringLiteral("Marina"));
    application.setApplicationVersion(QStringLiteral("0.0.2"));
    application.setDesktopFileName(QStringLiteral("org.nitrux.marina"));
    application.setOrganizationName(QStringLiteral("Nitrux"));
    application.setOrganizationDomain(QStringLiteral("nitrux.org"));
    application.setWindowIcon(QIcon::fromTheme(QStringLiteral("user-desktop")));

    QString instanceDirectory =
        QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (instanceDirectory.isEmpty())
    {
        instanceDirectory =
            QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    }
    if (instanceDirectory.isEmpty() || !QDir().mkpath(instanceDirectory))
    {
        qCritical() << "Marina could not create its single-instance lock directory.";
        return -1;
    }

    QLockFile instanceLock(
        QDir(instanceDirectory).filePath(QStringLiteral("org.nitrux.marina.lock")));
    if (!instanceLock.tryLock())
    {
        if (instanceLock.error() == QLockFile::LockFailedError)
        {
            qInfo() << "Marina is already running.";
            return 0;
        }

        qCritical() << "Marina could not acquire its single-instance lock.";
        return -1;
    }

    KAboutData aboutData(
        QStringLiteral("marina"),
        i18n("Marina"),
        QStringLiteral("0.0.2"),
        i18n("Workspace dock for Nitrux built with MauiKit and LayerShell-Qt."),
        KAboutLicense::BSD_3_Clause,
        i18n("© %1 Nitrux Latinoamericana S.C.", QString::number(QDate::currentDate().year())));
    aboutData.setHomepage(QStringLiteral("https://github.com/Nitrux/marina"));
    aboutData.setBugAddress(QByteArrayLiteral("https://github.com/Nitrux/marina/issues"));
    aboutData.setDesktopFileName(QByteArrayLiteral("org.nitrux.marina"));
    aboutData.setOrganizationDomain(QByteArrayLiteral("org.nitrux.marina"));
    aboutData.setProgramLogo(application.windowIcon());
    KAboutData::setApplicationData(aboutData);

    MauiApp::instance();
    MauiApp::instance()->setIconName(QStringLiteral("user-desktop"));

    DockModel dockModel;
    Marina::GlobalShortcutController globalShortcutController(&dockModel);
    AutoHideInputController autoHideInputController;
    LayerShellHelper layerShellHelper;
    QQmlApplicationEngine engine;
    engine.addImageProvider(QStringLiteral("windowpreview"), new Marina::WindowPreviewProvider);
    QObject::connect(&globalShortcutController,
                     &Marina::GlobalShortcutController::launcherPressed,
                     &dockModel,
                     [&dockModel](int index) { dockModel.launchPinnedNew(index); });

    engine.rootContext()->setContextObject(new KLocalizedQmlContext(&engine));
    engine.rootContext()->setContextProperty(QStringLiteral("dockModel"), &dockModel);
    engine.rootContext()->setContextProperty(QStringLiteral("globalShortcutController"),
                                              &globalShortcutController);
    engine.rootContext()->setContextProperty(QStringLiteral("autoHideInputController"),
                                              &autoHideInputController);

    engine.rootContext()->setContextProperty(QStringLiteral("layerShellHelper"), &layerShellHelper);
    QQmlComponent component(&engine, QUrl(QStringLiteral("qrc:/app/marina/main.qml")));
    if (component.isError())
    {
        for (const QQmlError &error : component.errors())
            qWarning().noquote() << error.toString();
        return -1;
    }

    bool allScreens = dockModel.screenPlacement() == QLatin1String("all");
    QHash<QScreen *, QPointer<QWindow>> screenWindows;
    QPointer<QWindow> activeScreenWindow;

    const auto createDock = [&](QScreen *screen) -> QWindow * {
        if ((allScreens && !isUsableScreen(screen))
            || (!allScreens && !hasUsableScreen()))
            return nullptr;

        if (allScreens && screen && screenWindows.value(screen))
            return screenWindows.value(screen);
        if (!allScreens && activeScreenWindow)
            return activeScreenWindow;

        QObject *object = component.create(engine.rootContext());
        auto *window = qobject_cast<QWindow *>(object);
        if (!window)
        {
            delete object;
            for (const QQmlError &error : component.errors())
                qWarning().noquote() << error.toString();
            return nullptr;
        }

        if (screen)
            window->setScreen(screen);
        window->close();
        configureLayerShellWindow(window, &dockModel, !allScreens);
        window->show();

        const auto updateFullscreenVisibility = [window, &dockModel]() {
            if (dockModel.showAboveFullscreen())
            {
                window->setVisible(true);
                return;
            }

            const QString screenName =
                window->screen() ? window->screen()->name() : QString();
            window->setVisible(!dockModel.fullscreenActiveOnScreen(screenName));
        };
        QObject::connect(&dockModel,
                         &DockModel::fullscreenActiveChanged,
                         window,
                         updateFullscreenVisibility);
        QObject::connect(&dockModel,
                         &DockModel::showAboveFullscreenChanged,
                         window,
                         updateFullscreenVisibility);
        QObject::connect(window,
                         &QWindow::screenChanged,
                         window,
                         updateFullscreenVisibility);
        updateFullscreenVisibility();

        if (allScreens && screen)
        {
            screenWindows.insert(screen, window);
            QObject::connect(window, &QObject::destroyed, &application, [&, screen, window]() {
                if (screenWindows.value(screen) == window)
                    screenWindows.remove(screen);
            });
        }
        else
        {
            activeScreenWindow = window;
            QObject::connect(window, &QObject::destroyed, &application, [&, window]() {
                if (activeScreenWindow == window)
                    activeScreenWindow.clear();
            });
        }
        return window;
    };

    const auto rebuildDocks = [&]() {
        for (const QPointer<QWindow> &window : std::as_const(screenWindows))
        {
            if (window)
            {
                window->close();
                window->deleteLater();
            }
        }
        screenWindows.clear();
        if (activeScreenWindow)
        {
            activeScreenWindow->close();
            activeScreenWindow->deleteLater();
            activeScreenWindow.clear();
        }

        allScreens = dockModel.screenPlacement() == QLatin1String("all");
        if (allScreens)
        {
            for (QScreen *screen : application.screens())
            {
                if (isUsableScreen(screen))
                    createDock(screen);
            }
        }
        else
        {
            createDock(nullptr);
        }
    };

    rebuildDocks();

    QObject::connect(&dockModel,
                     &DockModel::screenPlacementChanged,
                     &application,
                     rebuildDocks);
    QObject::connect(&application, &QGuiApplication::screenAdded, &application,
                     [&](QScreen *screen) {
                         if (!isUsableScreen(screen))
                             return;

                         if (allScreens)
                             createDock(screen);
                         else if (!activeScreenWindow)
                             createDock(nullptr);
                     });
    QObject::connect(&application, &QGuiApplication::screenRemoved, &application,
                     [&](QScreen *screen) {
                         if (screenWindows.value(screen))
                         {
                             screenWindows.value(screen)->close();
                             screenWindows.value(screen)->deleteLater();
                         }
                         screenWindows.remove(screen);

                         if (activeScreenWindow
                             && (activeScreenWindow->screen() == screen || !hasUsableScreen()))
                         {
                             activeScreenWindow->close();
                             activeScreenWindow->deleteLater();
                             activeScreenWindow.clear();
                         }

                         QTimer::singleShot(0, &application, [&]() {
                             if (!allScreens && !activeScreenWindow && hasUsableScreen())
                                 createDock(nullptr);
                         });
                     });

    return application.exec();
}

#include "main.moc"
