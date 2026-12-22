/** @fileoverview niri IPC, answering in the JSON shapes hyprctl uses.
 *
 *  The rest of the app was written against `hyprctl -j`. Translating niri's
 *  replies here keeps those callers, and merges from upstream, nearly intact. */
#pragma once

#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QRect>
#include <QSize>
#include <QString>
#include <QVector>
#include <QtTypes>

struct MonitorInfo;
struct WindowTarget;

namespace niri {

/// One tiled window as niri describes it: its place in the scrolling layout is
/// known, its place on screen is not. Sizes are logical.
struct Tile {
  int column = 0;
  int row = 0;
  QSizeF tile;
  QRectF window; ///< The window inside its tile.
  bool active = false;
  double lastFocus = 0.0;
};

/// True when this session runs on niri rather than Hyprland.
[[nodiscard]] bool active();

/// Sends one IPC request and returns the payload inside "Ok", or an undefined
/// value when niri is unreachable, slow, or refuses the request.
[[nodiscard]] QJsonValue request(const QJsonValue &request, int timeoutMs = 500);
/// Runs one niri action, such as "CenterWindow", with its arguments.
bool action(const QString &name, const QJsonObject &arguments);

/// Every enabled output in the shape of `hyprctl -j monitors`.
[[nodiscard]] QJsonArray monitors(int timeoutMs = 500);
/// Translates niri's Outputs and Workspaces replies. Split out for tests.
[[nodiscard]] QJsonArray monitorsFromReplies(const QJsonObject &outputs,
                                             const QJsonArray &workspaces);

/// The usable size of an output, which niri does not report over IPC. The pin
/// process measures it with a layer surface and records it here, so that
/// monitors() can answer with a "reserved" entry.
void setWorkAreaSize(const QString &output, const QSize &size);

/// Selectable windows on the monitor's active workspace, back to front.
/// niri reports positions for floating windows only; tiled ones are found by
/// matching their known sizes against the edges in the captured frame.
[[nodiscard]] QVector<WindowTarget> windowTargets(const MonitorInfo &monitor,
                                                  const QImage &frame);
/// Logical rectangles for `tiles` in `frame`, in the same order. Tiles that
/// are off screen, or all of them when no placement fits, come back empty.
[[nodiscard]] QVector<QRectF> locateTiles(const QVector<Tile> &tiles,
                                          const QImage &frame, qreal scale,
                                          qreal gap);
/// The `gaps` value from niri's config, following its includes.
[[nodiscard]] qreal configuredGap(const QString &configPath);

/// Waits for this process's window with `title`, then floats, optionally
/// resizes, and centers it. Blocks; call it from a worker.
bool floatOwnWindow(const QString &title, const QSize &size);

} // namespace niri
