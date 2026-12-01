#include "yad_view.hpp"

#include "yad/engine.hpp"
#include "yad/posix_platform.hpp"

#include <QDir>
#include <QFileInfo>
#include <QMouseEvent>
#include <QPainter>
#include <QUrl>
#include <QWheelEvent>

#include <algorithm>
#include <string>

namespace {
constexpr int kMinEngineWidth = 16;
constexpr int kBusyStepMs = 20;   // while an HTTP fetch / photo download is in flight
constexpr int kIdleStepMs = 50;   // otherwise (HA WebSocket, render deadline)
}  // namespace

YadView::YadView(QQuickItem *parent) : QQuickPaintedItem(parent) {
    setAcceptedMouseButtons(Qt::LeftButton);
    setAntialiasing(false);
    setOpaquePainting(false);

    timer_.setSingleShot(true);
    connect(&timer_, &QTimer::timeout, this, &YadView::tick);

    reloadDebounce_.setSingleShot(true);
    reloadDebounce_.setInterval(250);
    connect(&reloadDebounce_, &QTimer::timeout, this, &YadView::reload);
    connect(&watcher_, &QFileSystemWatcher::fileChanged, this, [this] { reloadDebounce_.start(); });
    connect(&watcher_, &QFileSystemWatcher::directoryChanged, this, [this] { reloadDebounce_.start(); });
}

YadView::~YadView() = default;

void YadView::setConfigPath(const QString &path) {
    if (path == configPath_) return;
    configPath_ = path;
    Q_EMIT configPathChanged();
    watchConfig();
    reload();
}

void YadView::setRenderHeight(int h) {
    h = std::clamp(h, 16, 4096);
    if (h == renderHeight_) return;
    renderHeight_ = h;
    Q_EMIT renderHeightChanged();
    syncSize();
}

void YadView::setPixelScale(int s) {
    s = std::clamp(s, 1, 8);
    if (s == pixelScale_) return;
    pixelScale_ = s;
    Q_EMIT pixelScaleChanged();
    syncSize();
}

void YadView::setLocalSensors(bool on) {
    if (on == localSensors_) return;
    localSensors_ = on;
    Q_EMIT localSensorsChanged();
    if (engine_) recreateEngine();
}

int YadView::pageCount() const { return engine_ ? engine_->pageCount() : 0; }
int YadView::currentPage() const { return engine_ ? engine_->currentPage() : 0; }

QString YadView::resolvedConfigPath() const {
    QString p = configPath_.trimmed();
    if (p.startsWith(QLatin1String("file:"))) p = QUrl(p).toLocalFile();
    if (p.startsWith(QLatin1String("~/"))) p = QDir::homePath() + p.mid(1);
    if (!p.isEmpty()) return p;

    const QString user = QDir::homePath() + QStringLiteral("/.config/G19Daemon/dashboard.json");
    if (QFileInfo::exists(user)) return user;
    return QStringLiteral(YAD_DEFAULT_CONFIG_PATH);
}

void YadView::setError(const QString &e) {
    if (e == error_) return;
    error_ = e;
    Q_EMIT errorChanged();
    update();
}

void YadView::watchConfig() {
    if (!watcher_.files().isEmpty()) watcher_.removePaths(watcher_.files());
    if (!watcher_.directories().isEmpty()) watcher_.removePaths(watcher_.directories());
    const QFileInfo fi(resolvedConfigPath());
    // Watch the directory as well: editors save by renaming a new file over the old one,
    // which drops the file watch.
    if (fi.exists()) watcher_.addPath(fi.absoluteFilePath());
    if (fi.dir().exists()) watcher_.addPath(fi.absolutePath());
}

void YadView::recreateEngine() {
    engine_.reset();
    platform_ = std::make_unique<yad::PosixPlatform>(localSensors_);
    const int w = std::max(kMinEngineWidth, static_cast<int>(width()) / pixelScale_);
    engine_ = std::make_unique<yad::YadEngine>(*platform_, w, renderHeight_, yad::PixelFormat::RGB32, 0);
    configLoaded_ = false;
    loadConfig();
}

void YadView::loadConfig() {
    if (!engine_) return;
    const QString path = resolvedConfigPath();
    std::string err;
    if (!engine_->loadConfigFromFile(path.toStdString(), &err)) {
        // Keep showing the last good dashboard; a half-written file is common while editing.
        setError(QStringLiteral("%1: %2").arg(path, QString::fromStdString(err)));
        if (!configLoaded_) image_ = QImage();
        update();
        return;
    }
    configLoaded_ = true;
    setError(QString());
    Q_EMIT pageChanged();
    renderNow(true);
    engine_->step();
    const uint64_t nowWall = platform_->nowWallMs();
    nextRenderWallMs_ = yad::YadEngine::nextAlignedWallMs(nowWall, static_cast<uint64_t>(engine_->getIntervalMs()));
    timer_.start(kIdleStepMs);
}

void YadView::reload() {
    if (width() < 1) return;  // created on the first geometry change
    if (!engine_) {
        recreateEngine();
        return;
    }
    watchConfig();
    loadConfig();
}

void YadView::syncSize() {
    if (width() < 1) return;
    if (!engine_) {
        recreateEngine();
        return;
    }
    const int w = std::max(kMinEngineWidth, static_cast<int>(width()) / pixelScale_);
    if (w == engine_->width() && renderHeight_ == engine_->height()) {
        update();
        return;
    }
    engine_->resize(w, renderHeight_);
    if (configLoaded_) renderNow(false);
}

void YadView::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) {
    QQuickPaintedItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.size() != oldGeometry.size()) syncSize();
}

void YadView::renderNow(bool sampleSensors) {
    if (!engine_ || !configLoaded_) return;
    const uint64_t nowWall = platform_->nowWallMs();
    const yad::Framebuffer &fb = engine_->getFrame(platform_->nowMs(),
                                                   static_cast<std::time_t>(nowWall / 1000ULL),
                                                   sampleSensors);
    // RGB32 pixels are 0xFFRRGGBB, which is QImage::Format_RGB32.
    image_ = QImage(static_cast<const uchar *>(fb.rawData()), fb.width(), fb.height(),
                    static_cast<qsizetype>(fb.strideBytes()), QImage::Format_RGB32)
                 .copy();
    update();
}

void YadView::tick() {
    if (!engine_ || !configLoaded_) return;
    engine_->step();
    const uint64_t nowWall = platform_->nowWallMs();
    const uint64_t interval = static_cast<uint64_t>(engine_->getIntervalMs());
    if (nextRenderWallMs_ > nowWall + interval + 1000ULL) {
        // Wall clock jumped back (suspend/resume, NTP).
        nextRenderWallMs_ = yad::YadEngine::nextAlignedWallMs(nowWall, interval);
    }
    if (nowWall >= nextRenderWallMs_) {
        renderNow(true);
        nextRenderWallMs_ = yad::YadEngine::advanceAlignedWallMs(nextRenderWallMs_, nowWall, interval);
    }
    timer_.start(engine_->hasActiveWork() ? kBusyStepMs : kIdleStepMs);
}

void YadView::paint(QPainter *painter) {
    if (!image_.isNull()) {
        painter->setRenderHint(QPainter::SmoothPixmapTransform, false);
        // Top-aligned: when the item is shorter than the dashboard the bottom is cut off.
        painter->drawImage(QRectF(0, 0, image_.width() * pixelScale_, image_.height() * pixelScale_), image_);
    }
    if (!error_.isEmpty() && image_.isNull()) {
        painter->setPen(Qt::red);
        painter->drawText(boundingRect().adjusted(2, 2, -2, -2), Qt::TextWordWrap | Qt::AlignLeft | Qt::AlignTop,
                          error_);
    }
}

void YadView::mousePressEvent(QMouseEvent *event) {
    if (!engine_ || !configLoaded_) {
        event->ignore();
        return;
    }
    const QPointF p = event->position();
    const int x = static_cast<int>(p.x()) / pixelScale_;
    const int y = static_cast<int>(p.y()) / pixelScale_;
    if (engine_->handleTap(x, y)) {
        event->accept();
        Q_EMIT pageChanged();
        renderNow(false);
        nextRenderWallMs_ = yad::YadEngine::nextAlignedWallMs(platform_->nowWallMs(),
                                                              static_cast<uint64_t>(engine_->getIntervalMs()));
    } else {
        event->ignore();
    }
}

void YadView::nextPage() {
    if (!engine_ || engine_->pageCount() < 2) return;
    engine_->nextPage();
    Q_EMIT pageChanged();
    renderNow(false);
}

void YadView::prevPage() {
    if (!engine_ || engine_->pageCount() < 2) return;
    engine_->prevPage();
    Q_EMIT pageChanged();
    renderNow(false);
}

void YadView::wheelEvent(QWheelEvent *event) {
    if (!engine_ || engine_->pageCount() < 2) {
        event->ignore();
        return;
    }
    wheelAccum_ += event->angleDelta().y();
    while (wheelAccum_ >= 120) {
        wheelAccum_ -= 120;
        prevPage();
    }
    while (wheelAccum_ <= -120) {
        wheelAccum_ += 120;
        nextPage();
    }
    event->accept();
}
