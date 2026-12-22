/** @fileoverview Checks niri reply translation and tiled-window location. */
#include "niri-smoke.hpp"
#include "niri.hpp"

#include <QColor>
#include <QFile>
#include <QImage>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QRect>
#include <QTemporaryDir>

#include <cmath>

namespace {
bool near(const QRectF &a, const QRectF &b) {
  return std::abs(a.x() - b.x()) <= 1 && std::abs(a.y() - b.y()) <= 1 &&
         std::abs(a.width() - b.width()) <= 1 && std::abs(a.height() - b.height()) <= 1;
}

niri::Tile tile(int column, int row, qreal width, qreal height, bool active = false) {
  return {column, row, {width, height}, {0, 0, width, height}, active, active ? 2.0 : 1.0};
}

/// Paints `windows` (logical) over a gradient, as a compositor would show them.
QImage screen(const QSize &size, qreal scale, const QVector<QRectF> &windows) {
  QImage image(size, QImage::Format_RGB32);
  for (int y = 0; y < size.height(); ++y) {
    for (int x = 0; x < size.width(); ++x)
      image.setPixel(x, y, qRgb(90 + x * 60 / size.width(), 120, 90 + y * 60 / size.height()));
  }
  QPainter painter(&image);
  for (const QRectF &window : windows)
    painter.fillRect(QRect(qRound(window.x() * scale), qRound(window.y() * scale),
                           qRound(window.width() * scale), qRound(window.height() * scale)),
                     QColor(20, 24, 30));
  return image;
}
} // namespace

bool runNiriSmoke(QString &error) {
  // A column scrolled half out on the left, a narrow active one, and a stack.
  const QVector<QRectF> shown{{-588, 58, 942, 1010}, {366, 58, 617, 1010},
                              {995, 58, 942, 499}, {995, 569, 942, 499}};
  const QVector<niri::Tile> tiles{tile(1, 1, 942, 1010), tile(2, 1, 617, 1010, true),
                                  tile(3, 1, 942, 499), tile(3, 2, 942, 499)};
  for (const qreal scale : {1.0, 1.5}) {
    const QSize pixels(qRound(1920 * scale), qRound(1080 * scale));
    const auto found = niri::locateTiles(tiles, screen(pixels, scale, shown), scale, 12);
    for (qsizetype index = 0; index < shown.size(); ++index) {
      if (!near(found.at(index), shown.at(index).intersected(QRectF(0, 0, 1920, 1080)))) {
        error = QStringLiteral("niri tile %1 was located wrongly at scale %2").arg(index).arg(scale);
        return false;
      }
    }
  }
  // Nothing on screen matches: say so rather than guess.
  QImage blank(1920, 1080, QImage::Format_RGB32);
  blank.fill(Qt::gray);
  for (const QRectF &rect : niri::locateTiles(tiles, blank, 1.0, 12)) {
    if (!rect.isEmpty()) {
      error = QStringLiteral("niri tiles were located on a blank screen");
      return false;
    }
  }

  const QJsonObject outputs = QJsonDocument::fromJson(R"({
    "DP-1":{"modes":[{"width":3840,"height":2160}],"current_mode":0,
      "logical":{"x":1920,"y":0,"width":1440,"height":2560,"scale":1.5,"transform":"90"}},
    "HDMI-A-1":{"modes":[],"current_mode":null,"logical":null}})").object();
  const QJsonArray workspaces = QJsonDocument::fromJson(R"([
    {"id":3,"output":"DP-1","is_active":false,"is_focused":false},
    {"id":7,"output":"DP-1","is_active":true,"is_focused":true}])").array();
  niri::setWorkAreaSize(QStringLiteral("DP-1"), {1440, 2514});
  const QJsonArray monitors = niri::monitorsFromReplies(outputs, workspaces);
  const QJsonObject monitor = monitors.at(0).toObject();
  if (monitors.size() != 1 || !monitor.value(QStringLiteral("focused")).toBool() ||
      monitor.value(QStringLiteral("width")).toInt() != 3840 ||
      monitor.value(QStringLiteral("transform")).toInt() != 1 ||
      monitor.value(QStringLiteral("activeWorkspace")).toObject().value(QStringLiteral("id")).toInt() != 7 ||
      monitor.value(QStringLiteral("reserved")).toArray() != QJsonArray{0, 0, 0, 46}) {
    error = QStringLiteral("niri outputs were translated wrongly");
    return false;
  }

  const QTemporaryDir directory;
  QFile config(directory.filePath(QStringLiteral("config.kdl")));
  QFile included(directory.filePath(QStringLiteral("layout.kdl")));
  if (!config.open(QIODevice::WriteOnly) || !included.open(QIODevice::WriteOnly))
    return false;
  config.write("layout {\n  gaps 4\n}\ninclude \"layout.kdl\"\n");
  included.write("// gaps 99\nlayout {\n  gaps 12 // between windows\n}\n");
  config.close();
  included.close();
  if (niri::configuredGap(config.fileName()) != 12.0 ||
      niri::configuredGap(QStringLiteral("/nonexistent")) != 16.0) {
    error = QStringLiteral("niri's configured gap was read wrongly");
    return false;
  }
  return true;
}
