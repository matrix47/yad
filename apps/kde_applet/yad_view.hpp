#pragma once

#include <QFileSystemWatcher>
#include <QImage>
#include <QQuickPaintedItem>
#include <QTimer>
#include <QtQml/qqmlregistration.h>

#include <memory>

namespace yad {
class PosixPlatform;
class YadEngine;
}

// Renders a YAD dashboard. The dashboard is `renderHeight` pixels tall (times `pixelScale`)
// whatever the item's height: a shorter item crops the bottom. The width follows the item.
class YadView : public QQuickPaintedItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString configPath READ configPath WRITE setConfigPath NOTIFY configPathChanged)
    Q_PROPERTY(int renderHeight READ renderHeight WRITE setRenderHeight NOTIFY renderHeightChanged)
    Q_PROPERTY(int pixelScale READ pixelScale WRITE setPixelScale NOTIFY pixelScaleChanged)
    Q_PROPERTY(bool localSensors READ localSensors WRITE setLocalSensors NOTIFY localSensorsChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
    Q_PROPERTY(int pageCount READ pageCount NOTIFY pageChanged)
    Q_PROPERTY(int currentPage READ currentPage NOTIFY pageChanged)

public:
    explicit YadView(QQuickItem *parent = nullptr);
    ~YadView() override;

    QString configPath() const { return configPath_; }
    void setConfigPath(const QString &path);
    int renderHeight() const { return renderHeight_; }
    void setRenderHeight(int h);
    int pixelScale() const { return pixelScale_; }
    void setPixelScale(int s);
    bool localSensors() const { return localSensors_; }
    void setLocalSensors(bool on);
    QString error() const { return error_; }
    int pageCount() const;
    int currentPage() const;

    // The config file actually loaded (configPath with ~ expanded, or the default).
    Q_INVOKABLE QString resolvedConfigPath() const;
    Q_INVOKABLE void reload();
    Q_INVOKABLE void nextPage();
    Q_INVOKABLE void prevPage();

    void paint(QPainter *painter) override;

Q_SIGNALS:
    void configPathChanged();
    void renderHeightChanged();
    void pixelScaleChanged();
    void localSensorsChanged();
    void errorChanged();
    void pageChanged();

protected:
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    void mousePressEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;

private:
    void recreateEngine();
    void loadConfig();
    void syncSize();
    void tick();
    void renderNow(bool sampleSensors);
    void setError(const QString &e);
    void watchConfig();

    std::unique_ptr<yad::PosixPlatform> platform_;
    std::unique_ptr<yad::YadEngine> engine_;
    QImage image_;
    QTimer timer_;
    QTimer reloadDebounce_;
    QFileSystemWatcher watcher_;
    QString configPath_;
    QString error_;
    int renderHeight_ = 240;
    int pixelScale_ = 1;
    bool localSensors_ = true;
    bool configLoaded_ = false;
    uint64_t nextRenderWallMs_ = 0;
    int wheelAccum_ = 0;
};
