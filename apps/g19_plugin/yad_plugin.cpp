#include "yad_plugin.hpp"
#include "g19keys.hpp"

#include "yad/engine.hpp"
#include "yad/posix_platform.hpp"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QPainter>
#include <algorithm>

static void initYadResources() {
    Q_INIT_RESOURCE(yad);
}

YadPlugin::YadPlugin(QObject *parent) : QObject(parent) {
    initYadResources();

    screen_ = new Gscreen(QImage(QStringLiteral(":/yad/icon.png")), QStringLiteral("YAD"));
    platform_ = std::make_unique<yad::PosixPlatform>(true);
    engine_ = std::make_unique<yad::YadEngine>(*platform_, 320, 240, yad::PixelFormat::RGB32);

    watcher_ = new QFileSystemWatcher(this);
    connect(watcher_, &QFileSystemWatcher::fileChanged, this, &YadPlugin::scheduleReload);
    connect(watcher_, &QFileSystemWatcher::directoryChanged, this, &YadPlugin::scheduleReload);

    reloadDebounce_ = new QTimer(this);
    reloadDebounce_->setSingleShot(true);
    reloadDebounce_->setInterval(100);
    connect(reloadDebounce_, &QTimer::timeout, this, &YadPlugin::reloadConfig);

    stepTimer_ = new QTimer(this);
    stepTimer_->setTimerType(Qt::PreciseTimer);
    stepTimer_->setInterval(50);
    connect(stepTimer_, &QTimer::timeout, this, &YadPlugin::onStep);

    loadConfig(true);
}

YadPlugin::~YadPlugin() {
    if (reloadDebounce_) reloadDebounce_->stop();
    if (stepTimer_) stepTimer_->stop();
    engine_.reset();
    platform_.reset();
    delete screen_;
}

void YadPlugin::armWatchers(const QString &cfgDir) {
    if (QDir(cfgDir).exists() && !watcher_->directories().contains(cfgDir)) {
        watcher_->addPath(cfgDir);
    }
    if (!activeConfigPath_.isEmpty() && QFile::exists(activeConfigPath_) &&
        !watcher_->files().contains(activeConfigPath_)) {
        watcher_->addPath(activeConfigPath_);
    }
}

void YadPlugin::scheduleReload() {
    if (reloadDebounce_) reloadDebounce_->start();
}

void YadPlugin::loadConfig(bool isInitial) {
    const QString cfgDir = QDir::homePath() + QStringLiteral("/.config/G19Daemon");
    const QString yadCfg = cfgDir + QStringLiteral("/yad.json");
    const QString dashCfg = cfgDir + QStringLiteral("/dashboard.json");
    const QString installedCfg = QStringLiteral(YAD_INSTALLED_CONFIG_PATH);
    const QString fallbackCfg = QStringLiteral(YAD_FALLBACK_CONFIG_PATH);
    const QString defaultCfg = QFile::exists(installedCfg) ? installedCfg : fallbackCfg;

    QString chosen;
    if (QFile::exists(yadCfg)) chosen = yadCfg;
    else if (QFile::exists(dashCfg)) chosen = dashCfg;
    else chosen = defaultCfg;

    activeConfigPath_ = chosen;
    armWatchers(cfgDir);
    // A reload recreates the exporters (counters restart at 0), so forget what was already logged.
    seenSlow_.clear();
    seenFail_.clear();

    std::string err;
    if (!engine_->loadConfigFromFile(activeConfigPath_.toStdString(), &err)) {
        qWarning() << "YadPlugin config load failed:" << QString::fromStdString(err);
        if (isInitial && activeConfigPath_ != defaultCfg && QFile::exists(defaultCfg)) {
            engine_->loadConfigFromFile(defaultCfg.toStdString(), &err);
        } else {
            return;
        }
    }
}

void YadPlugin::reloadConfig() {
    loadConfig(false);
    if (isActive_) {
        const uint64_t nowWall = platform_->nowWallMs();
        const uint64_t interval = static_cast<uint64_t>(engine_->getIntervalMs());
        nextRenderWallMs_ = yad::YadEngine::nextAlignedWallMs(nowWall, interval);
        pushFrame(engine_->getFrame(true, static_cast<std::time_t>(nowWall / 1000ULL)));
        engine_->step();
    }
}

QString YadPlugin::getName() {
    return QStringLiteral("YAD");
}

QImage YadPlugin::getIcon() {
    return QImage(QStringLiteral(":/yad/menu_icon.png"));
}

bool YadPlugin::isPopup() {
    return false;
}

QObject *YadPlugin::getQObject() {
    return this;
}

void YadPlugin::setActive(bool active) {
    isActive_ = active;
    if (active) {
        const uint64_t nowWall = platform_->nowWallMs();
        const uint64_t interval = static_cast<uint64_t>(engine_->getIntervalMs());
        nextRenderWallMs_ = yad::YadEngine::nextAlignedWallMs(nowWall, interval);
        pushFrame(engine_->getFrame(true, static_cast<std::time_t>(nowWall / 1000ULL)));
        engine_->step();
        retuneStepTimer();
        stepTimer_->start();
    } else {
        stepTimer_->stop();
    }
}

void YadPlugin::lKeys(int keys) {
    if (!isActive_) return;
    if (keys & G19_KEY_LRIGHT) {
        engine_->nextPage();
        const uint64_t nowWall = platform_->nowWallMs();
        const uint64_t interval = static_cast<uint64_t>(engine_->getIntervalMs());
        nextRenderWallMs_ = yad::YadEngine::nextAlignedWallMs(nowWall, interval);
        pushFrame(engine_->getFrame(false, static_cast<std::time_t>(nowWall / 1000ULL)));
        engine_->step();
    } else if (keys & G19_KEY_LLEFT) {
        engine_->prevPage();
        const uint64_t nowWall = platform_->nowWallMs();
        const uint64_t interval = static_cast<uint64_t>(engine_->getIntervalMs());
        nextRenderWallMs_ = yad::YadEngine::nextAlignedWallMs(nowWall, interval);
        pushFrame(engine_->getFrame(false, static_cast<std::time_t>(nowWall / 1000ULL)));
        engine_->step();
    } else if (keys & G19_KEY_LOK) {
        const uint64_t nowWall = platform_->nowWallMs();
        const uint64_t interval = static_cast<uint64_t>(engine_->getIntervalMs());
        nextRenderWallMs_ = yad::YadEngine::nextAlignedWallMs(nowWall, interval);
        pushFrame(engine_->getFrame(true, static_cast<std::time_t>(nowWall / 1000ULL)));
        engine_->step();
    }
}

void YadPlugin::mKeys(int) {}

void YadPlugin::onStep() {
    if (!isActive_) return;
    engine_->step();

    const uint64_t nowWall = platform_->nowWallMs();
    const uint64_t interval = static_cast<uint64_t>(engine_->getIntervalMs());
    if (nextRenderWallMs_ > nowWall + interval + 1000ULL) {
        nextRenderWallMs_ = yad::YadEngine::nextAlignedWallMs(nowWall, interval);
    }
    if (nowWall >= nextRenderWallMs_) {
        const std::time_t wallSec = static_cast<std::time_t>(nowWall / 1000ULL);
        pushFrame(engine_->getFrame(true, wallSec));
        nextRenderWallMs_ = yad::YadEngine::advanceAlignedWallMs(nextRenderWallMs_, nowWall, interval);
        logExporterDiagnostics();
    }
    retuneStepTimer();
}

// Each scrape phase (connect, request, response) waits for the next step() tick, so a fixed 50 ms
// timer adds up to ~150 ms per scrape. Tick fast only while a fetch is in flight or due.
void YadPlugin::retuneStepTimer() {
    const int wantMs = engine_->hasActiveWork() ? 5 : 50;
    if (stepTimer_->interval() != wantMs) stepTimer_->setInterval(wantMs);
}

void YadPlugin::logExporterDiagnostics() {
    const size_t count = engine_->exporterCount();
    seenSlow_.resize(count, 0);
    seenFail_.resize(count, 0);
    for (size_t i = 0; i < count; ++i) {
        const yad::YadEngine::ExporterDiag d = engine_->exporterDiagnostics(i);
        if (d.failCount != seenFail_[i]) {
            seenFail_[i] = d.failCount;
            qWarning().noquote() << QStringLiteral("[yad fail %1] fails=%2 err=%3")
                                        .arg(QString::fromUtf8(d.name))
                                        .arg(d.failCount)
                                        .arg(QString::fromUtf8(d.lastError));
        }
        if (d.slowPollCount != seenSlow_[i]) {
            seenSlow_[i] = d.slowPollCount;
            qWarning().noquote() << QStringLiteral("[yad slow %1] #%2 %3")
                                        .arg(QString::fromUtf8(d.name))
                                        .arg(d.slowPollCount)
                                        .arg(QString::fromUtf8(d.lastSlowPoll));
        }
    }
}

void YadPlugin::pushFrame(const yad::Framebuffer &fb) {
    if (!isActive_) return;
    const QImage frame(reinterpret_cast<const uchar *>(fb.data32()),
                       fb.width(),
                       fb.height(),
                       fb.strideBytes(),
                       QImage::Format_RGB32);
    QPainter *p = screen_->beginFullScreen();
    p->drawImage(0, 0, frame);
    screen_->end();
    emit doAction(displayFullScreen, screen_);
}
