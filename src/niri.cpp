/** @fileoverview niri IPC, answering in the JSON shapes hyprctl uses. */
#include "niri.hpp"
#include "capture.hpp"

#include <QByteArray>
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QIODevice>
#include <QJsonDocument>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QSet>
#include <QThread>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace niri {
namespace {

/// Closes a socket on every return path.
class Socket {
public:
  Socket() : fd_(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) {}
  ~Socket() {
    if (fd_ >= 0)
      ::close(fd_);
  }
  Socket(const Socket &) = delete;
  Socket &operator=(const Socket &) = delete;
  [[nodiscard]] int fd() const { return fd_; }
  [[nodiscard]] bool wait(short events, const QDeadlineTimer &deadline) const {
    pollfd descriptor{fd_, events, 0};
    for (;;) {
      const int remaining = static_cast<int>(deadline.remainingTime());
      const int result = ::poll(&descriptor, 1, remaining);
      if (result > 0)
        return true;
      if (result == 0 || errno != EINTR)
        return false;
    }
  }

private:
  int fd_;
};

QByteArray exchange(QByteArray message, int timeoutMs) {
  const QByteArray path = qgetenv("NIRI_SOCKET");
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.isEmpty() || path.size() >= static_cast<qsizetype>(sizeof address.sun_path))
    return {};
  std::memcpy(address.sun_path, path.constData(), static_cast<std::size_t>(path.size()));
  const QDeadlineTimer deadline(timeoutMs);
  const Socket socket;
  if (socket.fd() < 0 ||
      ::connect(socket.fd(), reinterpret_cast<const sockaddr *>(&address),
                sizeof address) != 0)
    return {};
  message += '\n';
  qsizetype sent = 0;
  while (sent < message.size()) {
    const ssize_t count = ::send(socket.fd(), message.constData() + sent,
                                 static_cast<std::size_t>(message.size() - sent),
                                 MSG_NOSIGNAL);
    if (count > 0) {
      sent += count;
      continue;
    }
    const int failure = count < 0 ? errno : 0;
    if (failure != EINTR && (failure != EAGAIN || !socket.wait(POLLOUT, deadline)))
      return {};
  }
  QByteArray reply;
  char chunk[8192];
  while (!reply.contains('\n')) {
    const ssize_t count = ::recv(socket.fd(), chunk, sizeof chunk, 0);
    if (count > 0) {
      reply.append(chunk, count);
      continue;
    }
    const int failure = count < 0 ? errno : 0;
    if (failure != EINTR && (failure != EAGAIN || !socket.wait(POLLIN, deadline)))
      return {};
  }
  return reply.left(reply.indexOf('\n'));
}

int transformNumber(const QString &name) {
  // wl_output's numbering: quarter turns, plus four when flipped.
  int turns = 0;
  if (name.contains(QStringLiteral("90")))
    turns = 1;
  else if (name.contains(QStringLiteral("180")))
    turns = 2;
  else if (name.contains(QStringLiteral("270")))
    turns = 3;
  return turns + (name.startsWith(QStringLiteral("Flipped"), Qt::CaseInsensitive) ? 4 : 0);
}

QMutex workAreaMutex;
QHash<QString, QSize> &workAreas() {
  static QHash<QString, QSize> sizes;
  return sizes;
}

QSizeF sizeFrom(const QJsonValue &value) {
  const QJsonArray pair = value.toArray();
  return pair.size() == 2 ? QSizeF(pair.at(0).toDouble(), pair.at(1).toDouble()) : QSizeF();
}

QPointF pointFrom(const QJsonValue &value) {
  const QJsonArray pair = value.toArray();
  return pair.size() == 2 ? QPointF(pair.at(0).toDouble(), pair.at(1).toDouble()) : QPointF();
}

void readGaps(const QString &path, std::optional<qreal> &gap, QSet<QString> &seen) {
  static const QRegularExpression gapsPattern(
      QStringLiteral(R"(^\s*gaps\s+([0-9]+(?:\.[0-9]+)?))"));
  static const QRegularExpression includePattern(
      QStringLiteral(R"re(^\s*include\s+(?:optional=\S+\s+)?"([^"]+)")re"));
  const QString canonical = QFileInfo(path).canonicalFilePath();
  if (canonical.isEmpty() || seen.contains(canonical))
    return;
  seen.insert(canonical);
  QFile file(canonical);
  if (!file.open(QIODevice::ReadOnly))
    return;
  // Read in order: a later value overrides an earlier one, as in niri.
  while (!file.atEnd()) {
    const QString line = QString::fromUtf8(file.readLine());
    if (const auto match = gapsPattern.match(line); match.hasMatch())
      gap = match.captured(1).toDouble();
    else if (const auto include = includePattern.match(line); include.hasMatch())
      readGaps(QFileInfo(path).absoluteDir().filePath(include.captured(1)), gap, seen);
  }
}

bool differs(QRgb a, QRgb b) {
  constexpr int threshold = 6;
  return std::abs(qRed(a) - qRed(b)) > threshold ||
         std::abs(qGreen(a) - qGreen(b)) > threshold ||
         std::abs(qBlue(a) - qBlue(b)) > threshold;
}

/// A profile's value at an edge, allowing one pixel for rounding.
qreal edgeAt(const std::vector<qreal> &profile, int position) {
  qreal best = 0.0;
  for (int offset = -1; offset <= 1; ++offset) {
    const int index = position + offset;
    if (index > 0 && index < static_cast<int>(profile.size()))
      best = std::max(best, profile[static_cast<std::size_t>(index)] -
                                (offset == 0 ? 0.0 : 0.02));
  }
  return best;
}

} // namespace

bool active() {
  static const bool value = !qEnvironmentVariableIsEmpty("NIRI_SOCKET") &&
                            qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE");
  return value;
}

QJsonValue request(const QJsonValue &request, int timeoutMs) {
  // A bare string is a valid niri request but not a QJsonDocument root.
  const QByteArray message =
      request.isString()
          ? '"' + request.toString().toUtf8() + '"'
          : QJsonDocument(request.toObject()).toJson(QJsonDocument::Compact);
  const QJsonObject reply =
      QJsonDocument::fromJson(exchange(message, timeoutMs)).object();
  const QJsonValue ok = reply.value(QStringLiteral("Ok"));
  // Payloads arrive as {"Ok":{"Windows":[...]}}; actions answer "Handled".
  if (ok.isObject() && ok.toObject().size() == 1)
    return ok.toObject().constBegin().value();
  return ok;
}

bool action(const QString &name, const QJsonObject &arguments) {
  return request(QJsonObject{{QStringLiteral("Action"), QJsonObject{{name, arguments}}}})
             .toString() == QStringLiteral("Handled");
}

QJsonArray monitorsFromReplies(const QJsonObject &outputs,
                               const QJsonArray &workspaces) {
  QJsonArray result;
  for (auto it = outputs.constBegin(); it != outputs.constEnd(); ++it) {
    const QJsonObject output = it.value().toObject();
    const QJsonObject logical = output.value(QStringLiteral("logical")).toObject();
    if (logical.isEmpty())
      continue; // Connected but turned off.
    const int width = logical.value(QStringLiteral("width")).toInt();
    const int height = logical.value(QStringLiteral("height")).toInt();
    const qreal scale = logical.value(QStringLiteral("scale")).toDouble(1.0);
    const int transform =
        transformNumber(logical.value(QStringLiteral("transform")).toString());
    const QJsonArray modes = output.value(QStringLiteral("modes")).toArray();
    const QJsonValue current = output.value(QStringLiteral("current_mode"));
    // Mode sizes are before rotation, as Hyprland's are.
    QSize pixels(qRound(width * scale), qRound(height * scale));
    if (transform % 2 != 0)
      pixels.transpose();
    if (current.isDouble() && current.toInt() < modes.size()) {
      const QJsonObject mode = modes.at(current.toInt()).toObject();
      pixels = {mode.value(QStringLiteral("width")).toInt(),
                mode.value(QStringLiteral("height")).toInt()};
    }
    int workspaceId = 0;
    bool focused = false;
    for (const QJsonValue &value : workspaces) {
      const QJsonObject workspace = value.toObject();
      if (workspace.value(QStringLiteral("output")).toString() != it.key() ||
          !workspace.value(QStringLiteral("is_active")).toBool())
        continue;
      workspaceId = workspace.value(QStringLiteral("id")).toInt();
      focused = workspace.value(QStringLiteral("is_focused")).toBool();
    }
    QJsonObject monitor{
        {QStringLiteral("name"), it.key()},
        {QStringLiteral("focused"), focused},
        {QStringLiteral("x"), logical.value(QStringLiteral("x"))},
        {QStringLiteral("y"), logical.value(QStringLiteral("y"))},
        {QStringLiteral("width"), pixels.width()},
        {QStringLiteral("height"), pixels.height()},
        {QStringLiteral("scale"), scale},
        {QStringLiteral("transform"), transform},
        {QStringLiteral("activeWorkspace"),
         QJsonObject{{QStringLiteral("id"), workspaceId}}}};
    const QMutexLocker lock(&workAreaMutex);
    if (const auto area = workAreas().constFind(it.key()); area != workAreas().cend()) {
      // Which edge a bar occupies is unknown, and does not matter: pins are
      // layer surfaces that niri itself offsets past exclusive zones, so
      // their coordinates start at the usable area's corner.
      monitor.insert(QStringLiteral("reserved"),
                     QJsonArray{0, 0, std::max(0, width - area->width()),
                                std::max(0, height - area->height())});
    }
    result.push_back(monitor);
  }
  return result;
}

QJsonArray monitors(int timeoutMs) {
  return monitorsFromReplies(request(QStringLiteral("Outputs"), timeoutMs).toObject(),
                             request(QStringLiteral("Workspaces"), timeoutMs).toArray());
}

void setWorkAreaSize(const QString &output, const QSize &size) {
  const QMutexLocker lock(&workAreaMutex);
  workAreas().insert(output, size);
}

qreal configuredGap(const QString &configPath) {
  std::optional<qreal> gap;
  QSet<QString> seen;
  readGaps(configPath, gap, seen);
  return gap.value_or(16.0); // niri's default
}

QVector<QRectF> locateTiles(const QVector<Tile> &tiles, const QImage &frame,
                            qreal scale, qreal gap) {
  QVector<QRectF> result(tiles.size());
  if (tiles.isEmpty() || frame.isNull() || scale <= 0.0)
    return result;
  const QImage image = frame.convertToFormat(QImage::Format_RGB32);
  const int width = image.width();
  const int height = image.height();
  const auto pixels = [scale](qreal logical) { return qRound(logical * scale); };

  struct Column {
    std::vector<int> tiles; ///< Indexes into `tiles`, top to bottom.
    int left = 0;           ///< Offset along the scrolling strip.
    int width = 0;
    bool active = false;
  };
  std::map<int, Column> columns;
  for (int index = 0; index < tiles.size(); ++index)
    columns[tiles.at(index).column].tiles.push_back(index);
  qreal strip = 0.0;
  for (auto &[number, column] : columns) {
    std::ranges::sort(column.tiles, {}, [&](int index) { return tiles.at(index).row; });
    qreal stacked = gap * static_cast<qreal>(column.tiles.size() - 1);
    qreal columnWidth = 0.0;
    for (const int index : column.tiles) {
      stacked += tiles.at(index).tile.height();
      columnWidth = std::max(columnWidth, tiles.at(index).tile.width());
      column.active = column.active || tiles.at(index).active;
    }
    // Tabs share one place; only the one focused last is showing.
    if (stacked * scale > height + 1 && column.tiles.size() > 1) {
      const int shown = *std::ranges::max_element(
          column.tiles, {}, [&](int index) { return tiles.at(index).lastFocus; });
      column.tiles = {shown};
    }
    column.left = pixels(strip);
    column.width = pixels(columnWidth);
    strip += columnWidth + gap;
  }

  // How much of each column of pixels is a visible boundary.
  std::vector<qreal> vertical(static_cast<std::size_t>(width), 0.0);
  for (int y = 0; y < height; ++y) {
    const auto *line = reinterpret_cast<const QRgb *>(image.constScanLine(y));
    for (int x = 1; x < width; ++x)
      vertical[static_cast<std::size_t>(x)] += differs(line[x - 1], line[x]) ? 1.0 : 0.0;
  }
  for (qreal &value : vertical)
    value /= height;

  // The strip slides under the screen by an unknown amount. Try them all, and
  // keep the one that puts every visible column's sides on real boundaries.
  const int gapPixels = pixels(gap);
  const auto &lastColumn = columns.rbegin()->second;
  const bool filled = std::ranges::any_of(tiles, [&](const Tile &tile) {
    return tile.active && pixels(tile.tile.width()) >= width &&
           pixels(tile.tile.height()) >= height;
  });
  constexpr qreal minimumScore = 0.25;
  qreal bestScore = -1.0;
  int bestShift = 0;
  for (int shift = -width; shift <= lastColumn.left + lastColumn.width; ++shift) {
    qreal sum = 0.0;
    int edges = 0;
    bool valid = true;
    bool resting = false;
    for (const auto &[number, column] : columns) {
      const int left = column.left - shift;
      const int right = left + column.width;
      // niri keeps the active column in view, whole when it fits.
      if (column.active && (column.width <= width ? left < 0 || right > width
                                                 : right <= 0 || left >= width)) {
        valid = false;
        break;
      }
      for (const int edge : {left, right}) {
        if (edge <= 0 || edge >= width)
          continue;
        sum += edgeAt(vertical, edge);
        ++edges;
      }
      resting = resting || std::abs(left - gapPixels) <= 1 ||
                std::abs(right - (width - gapPixels)) <= 1;
    }
    if (!valid || (edges == 0 && !filled))
      continue;
    // Scrolling settles with some column against a side of the screen.
    const qreal score = (filled ? 1.0 : sum / edges) + (resting ? 0.05 : 0.0);
    if (score > bestScore) {
      bestScore = score;
      bestShift = shift;
    }
  }
  if (bestScore < minimumScore)
    return result;

  // Every column starts at the same height, below any bar. Find it the same way.
  struct Shown {
    const Column *column;
    std::vector<qreal> horizontal;
  };
  std::vector<Shown> shown;
  int tallest = 0;
  for (const auto &[number, column] : columns) {
    const int left = std::max(0, column.left - bestShift);
    const int right = std::min(width, column.left - bestShift + column.width);
    if (right - left < 2)
      continue;
    Shown entry{&column, std::vector<qreal>(static_cast<std::size_t>(height), 0.0)};
    for (int y = 1; y < height; ++y) {
      const auto *above = reinterpret_cast<const QRgb *>(image.constScanLine(y - 1));
      const auto *line = reinterpret_cast<const QRgb *>(image.constScanLine(y));
      int changed = 0;
      for (int x = left; x < right; ++x)
        changed += differs(above[x], line[x]) ? 1 : 0;
      entry.horizontal[static_cast<std::size_t>(y)] = static_cast<qreal>(changed) / (right - left);
    }
    qreal total = gap * static_cast<qreal>(column.tiles.size() - 1);
    for (const int index : column.tiles)
      total += tiles.at(index).tile.height();
    tallest = std::max(tallest, pixels(total));
    shown.push_back(std::move(entry));
  }
  int bestTop = 0;
  bestScore = -1.0;
  for (int top = 0; top <= std::max(0, height - tallest); ++top) {
    qreal sum = 0.0;
    int edges = 0;
    for (const Shown &entry : shown) {
      qreal offset = 0.0;
      for (const int index : entry.column->tiles) {
        const qreal tileHeight = tiles.at(index).tile.height();
        for (const int edge : {top + pixels(offset), top + pixels(offset + tileHeight)}) {
          if (edge <= 0 || edge >= height)
            continue;
          sum += edgeAt(entry.horizontal, edge);
          ++edges;
        }
        offset += tileHeight + gap;
      }
    }
    const qreal score = edges > 0 ? sum / edges : 0.0;
    if (score > bestScore) {
      bestScore = score;
      bestTop = top;
    }
  }

  const QRectF screen(0, 0, width / scale, height / scale);
  for (const Shown &entry : shown) {
    qreal offset = 0.0;
    for (const int index : entry.column->tiles) {
      const Tile &tile = tiles.at(index);
      const QPointF origin((entry.column->left - bestShift) / scale, bestTop / scale + offset);
      result[index] = tile.window.translated(origin).intersected(screen);
      offset += tile.tile.height() + gap;
    }
  }
  return result;
}

QVector<WindowTarget> windowTargets(const MonitorInfo &monitor, const QImage &frame) {
  struct Named {
    QString id;
    QString title;
    QString appId;
    QRect rect;
    double lastFocus = 0.0;
  };
  QVector<Named> tiled;
  QVector<Named> floating;
  QVector<Tile> tiles;
  const QRect screen(QPoint(), monitor.geometry.size());
  for (const QJsonValue &value : request(QStringLiteral("Windows")).toArray()) {
    const QJsonObject window = value.toObject();
    if (window.value(QStringLiteral("workspace_id")).toInt(-1) != monitor.workspaceId)
      continue;
    const QJsonObject layout = window.value(QStringLiteral("layout")).toObject();
    const QRectF inTile(pointFrom(layout.value(QStringLiteral("window_offset_in_tile"))),
                        sizeFrom(layout.value(QStringLiteral("window_size"))));
    const QJsonObject focused = window.value(QStringLiteral("focus_timestamp")).toObject();
    Named named;
    named.id = QString::number(window.value(QStringLiteral("id")).toInteger());
    named.title = window.value(QStringLiteral("title")).toString();
    named.appId = window.value(QStringLiteral("app_id")).toString();
    named.lastFocus = focused.value(QStringLiteral("secs")).toDouble() +
                      focused.value(QStringLiteral("nanos")).toDouble() / 1e9;
    if (named.title.isEmpty())
      named.title = named.appId.isEmpty() ? QStringLiteral("window") : named.appId;
    const QJsonValue position = layout.value(QStringLiteral("tile_pos_in_workspace_view"));
    if (position.isArray()) {
      named.rect = inTile.translated(pointFrom(position)).toRect().intersected(screen);
      if (!named.rect.isEmpty())
        (window.value(QStringLiteral("is_floating")).toBool() ? floating : tiled)
            .push_back(std::move(named));
      if (!window.value(QStringLiteral("is_floating")).toBool())
        tiles.push_back({}); // Keeps the two lists aligned; never located.
      continue;
    }
    const QJsonArray place = layout.value(QStringLiteral("pos_in_scrolling_layout")).toArray();
    if (place.size() != 2)
      continue;
    Tile tile;
    tile.column = place.at(0).toInt();
    tile.row = place.at(1).toInt();
    tile.tile = sizeFrom(layout.value(QStringLiteral("tile_size")));
    tile.window = inTile;
    tile.lastFocus = named.lastFocus;
    tiles.push_back(tile);
    tiled.push_back(std::move(named));
  }

  const bool located = std::ranges::any_of(tiled, [](const Named &w) { return !w.rect.isEmpty(); });
  if (!located && !tiles.isEmpty()) {
    // The column focused last is the one niri keeps in view.
    std::ranges::max_element(tiles, {}, &Tile::lastFocus)->active = true;
    QString config = qEnvironmentVariable("NIRI_CONFIG");
    if (config.isEmpty())
      config = QDir::home().filePath(QStringLiteral(".config/niri/config.kdl"));
    const auto rects = locateTiles(tiles, frame, monitor.scale, configuredGap(config));
    for (qsizetype index = 0; index < tiled.size(); ++index)
      tiled[index].rect = rects.at(index).toRect().intersected(screen);
  }
  std::ranges::sort(floating, {}, &Named::lastFocus);
  QVector<WindowTarget> result;
  for (const auto *group : {&tiled, &floating}) {
    for (const Named &window : *group) {
      if (!window.rect.isEmpty())
        result.push_back({window.rect, window.id, window.title, window.appId});
    }
  }
  return result;
}

bool floatOwnWindow(const QString &title, const QSize &size) {
  const qint64 pid = QCoreApplication::applicationPid();
  for (int attempt = 0; attempt < 20; ++attempt) {
    for (const QJsonValue &value : request(QStringLiteral("Windows")).toArray()) {
      const QJsonObject window = value.toObject();
      if (window.value(QStringLiteral("pid")).toInteger() != pid ||
          window.value(QStringLiteral("title")).toString() != title)
        continue;
      const QJsonValue id = window.value(QStringLiteral("id"));
      if (!window.value(QStringLiteral("is_floating")).toBool() &&
          !action(QStringLiteral("MoveWindowToFloating"), {{QStringLiteral("id"), id}}))
        return false;
      if (!size.isEmpty()) {
        const auto fixed = [&](int pixels) {
          return QJsonObject{{QStringLiteral("id"), id},
                             {QStringLiteral("change"),
                              QJsonObject{{QStringLiteral("SetFixed"), pixels}}}};
        };
        if (!action(QStringLiteral("SetWindowWidth"), fixed(size.width())) ||
            !action(QStringLiteral("SetWindowHeight"), fixed(size.height())))
          return false;
        QThread::msleep(60); // Center what the client has resized to.
      }
      return action(QStringLiteral("CenterWindow"), {{QStringLiteral("id"), id}});
    }
    QThread::msleep(50);
  }
  return false;
}

} // namespace niri
