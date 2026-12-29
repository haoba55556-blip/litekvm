// SPDX-FileCopyrightText: (C) 2026 LiteKVM Devs
// SPDX-License-Identifier: GPL-2.0-only
// LiteKVM mesh layout sync — control-plane TCP/25902, LAYOUT_UPDATE flood,
// last-write-wins by monotonic rev.
//
// Spec: docs/mesh-layout-sync-spec.md §3-§4 (litekvm-design repo)
#include "LayoutSync.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QNetworkProxy>

namespace litekvm {

namespace {
constexpr int kFrameHeaderBytes = 2;
constexpr int kMaxFrameSize = 65535; // max representable by 2-byte big-endian header
constexpr qint64 kHeartbeatMs = 10'000;

bool shouldAcceptLayout(const ScreenLayout &incoming, const std::optional<ScreenLayout> &current)
{
  if (!current)
    return incoming.rev >= 0;
  if (incoming.rev > current->rev)
    return true;
  // Deterministic tie-breaker for concurrent edits at the same rev (avoids split-brain).
  return incoming.rev == current->rev && incoming.updatedBy > current->updatedBy;
}
} // namespace

QByteArray LayoutSync::encodeFrame(const QJsonObject &obj)
{
  const QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Compact);
  if (payload.isEmpty() || payload.size() > kMaxFrameSize)
    return {};
  QByteArray frame;
  frame.reserve(kFrameHeaderBytes + payload.size());
  frame.append(char((payload.size() >> 8) & 0xFF));
  frame.append(char(payload.size() & 0xFF));
  frame.append(payload);
  return frame;
}

std::optional<QJsonObject> LayoutSync::decodeFrame(const QByteArray &payload)
{
  QJsonParseError err{};
  const QJsonDocument doc = QJsonDocument::fromJson(payload, &err);
  if (err.error != QJsonParseError::NoError || !doc.isObject())
    return std::nullopt;
  return doc.object();
}

QByteArray LayoutSync::canonicalLayoutBytes(const ScreenLayout &layout)
{
  QJsonArray screens;
  for (const auto &s : layout.screens) {
    screens.append(QJsonObject{{"device_id", s.deviceId}, {"x", s.x}, {"y", s.y}, {"w", s.w}, {"h", s.h}});
  }
  QByteArray out("litekvm-layout-v1|");
  out.append(QByteArray::number(layout.rev));
  out.append('|');
  out.append(layout.updatedBy.toUtf8());
  out.append('|');
  out.append(QJsonDocument(screens).toJson(QJsonDocument::Compact));
  return out;
}

QJsonObject LayoutSync::layoutToJson(const ScreenLayout &layout)
{
  QJsonArray screens;
  for (const auto &s : layout.screens) {
    screens.append(QJsonObject{{"device_id", s.deviceId}, {"x", s.x}, {"y", s.y}, {"w", s.w}, {"h", s.h}});
  }
  QJsonObject obj{
      {"type", "LAYOUT_UPDATE"},
      {"rev", layout.rev},
      {"updated_by", layout.updatedBy},
      {"ts", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
      {"screens", screens}
  };
  if (!layout.signature.isEmpty())
    obj.insert("sig", QString::fromLatin1(layout.signature.toBase64()));
  return obj;
}

std::optional<ScreenLayout> LayoutSync::layoutFromJson(const QJsonObject &obj)
{
  if (obj.value("type").toString() != QLatin1String("LAYOUT_UPDATE"))
    return std::nullopt;

  const QJsonValue revVal = obj.value("rev");
  if (!revVal.isDouble())
    return std::nullopt;

  ScreenLayout out;
  out.rev = revVal.toInteger(-1);
  out.updatedBy = obj.value("updated_by").toString();

  const auto arr = obj.value("screens").toArray();
  for (const auto &v : arr) {
    const auto o = v.toObject();
    ScreenRect r;
    r.deviceId = o.value("device_id").toString();
    r.x = o.value("x").toInt();
    r.y = o.value("y").toInt();
    r.w = o.value("w").toInt();
    r.h = o.value("h").toInt();
    if (!r.deviceId.isEmpty())
      out.screens.push_back(r);
  }
  const QString sigB64 = obj.value("sig").toString();
  if (!sigB64.isEmpty())
    out.signature = QByteArray::fromBase64(sigB64.toUtf8());
  if (out.rev < 0 || out.screens.empty())
    return std::nullopt;
  return out;
}

LayoutSync::LayoutSync(const DeviceIdentity &self, QObject *parent) : QObject(parent), m_self(self)
{
}

void LayoutSync::setTrustStore(const TrustStore *trust)
{
  m_trust = trust;
}

void LayoutSync::attachPeerSocket(QTcpSocket *sock)
{
  m_peers.insert(sock);
  connect(sock, &QTcpSocket::readyRead, this, &LayoutSync::onReadyRead, Qt::UniqueConnection);
  connect(sock, &QTcpSocket::disconnected, this, [this, sock] {
    m_peers.remove(sock);
    m_buffers.remove(sock);
    sock->deleteLater();
  });
}

void LayoutSync::onNewConnection()
{
  while (m_server.hasPendingConnections()) {
    QTcpSocket *sock = m_server.nextPendingConnection();
    if (!sock)
      continue;
    attachPeerSocket(sock);
    if (m_layout) {
      const QByteArray frame = encodeFrame(layoutToJson(*m_layout));
      if (!frame.isEmpty())
        sock->write(frame);
    }
  }
}

bool LayoutSync::start(quint16 port)
{
  connect(&m_server, &QTcpServer::newConnection, this, &LayoutSync::onNewConnection, Qt::UniqueConnection);
  if (!m_server.listen(QHostAddress::AnyIPv4, port))
    return false;
  startHeartbeat();
  return true;
}

void LayoutSync::stop()
{
  m_server.close();
  if (m_heartbeat)
    m_heartbeat->stop();
  const auto peers = m_peers;
  m_peers.clear();
  m_buffers.clear();
  for (auto *s : peers) {
    s->disconnectFromHost();
    s->deleteLater();
  }
}

void LayoutSync::connectToPeer(const QString &host, quint16 port)
{
  auto *sock = new QTcpSocket(this);
  sock->setProxy(QNetworkProxy::NoProxy); // 局域网直连，绕过系统代理
  connect(sock, &QTcpSocket::connected, this, [this, sock] {
    attachPeerSocket(sock);
    // bring the newcomer up to date immediately
    if (m_layout) {
      const QByteArray frame = encodeFrame(layoutToJson(*m_layout));
      if (!frame.isEmpty())
        sock->write(frame);
    }
    startHeartbeat();
  });
  connect(sock, &QTcpSocket::disconnected, this, [this, sock] {
    m_peers.remove(sock);
    m_buffers.remove(sock);
    sock->deleteLater();
  });
  sock->connectToHost(host, port);
}

void LayoutSync::publish(ScreenLayout layout)
{
  // rev must be strictly greater than anything we've seen
  layout.rev = qMax(m_lastRev + 1, layout.rev);
  layout.updatedBy = m_self.deviceId();
  layout.signature = m_self.sign(canonicalLayoutBytes(layout));
  applyIncoming(layout);
  broadcast(layoutToJson(layout));
}

bool LayoutSync::applyIncoming(const ScreenLayout &incoming)
{
  if (!shouldAcceptLayout(incoming, m_layout))
    return false;
  m_layout = incoming;
  m_lastRev = incoming.rev;
  Q_EMIT layoutChanged(*m_layout);
  return true;
}

void LayoutSync::broadcast(const QJsonObject &msg, QTcpSocket *exclude)
{
  const QByteArray frame = encodeFrame(msg);
  if (frame.isEmpty())
    return;
  for (auto *sock : std::as_const(m_peers)) {
    if (sock != exclude && sock->state() == QAbstractSocket::ConnectedState)
      sock->write(frame);
  }
}

void LayoutSync::startHeartbeat()
{
  if (!m_heartbeat) {
    m_heartbeat = new QTimer(this);
    connect(m_heartbeat, &QTimer::timeout, this, [this] {
      static const QByteArray ping = [] { return encodeFrame(QJsonObject{{"type", "PING"}}); }();
      for (auto *sock : std::as_const(m_peers)) {
        if (sock->state() == QAbstractSocket::ConnectedState)
          sock->write(ping);
      }
    });
  }
  if (!m_heartbeat->isActive())
    m_heartbeat->start(kHeartbeatMs);
}

void LayoutSync::onReadyRead()
{
  auto *sock = qobject_cast<QTcpSocket *>(sender());
  if (!sock)
    return;

  QByteArray &buf = m_buffers[sock];
  buf.append(sock->readAll());

  while (true) {
    if (buf.size() < kFrameHeaderBytes)
      return;
    const int len = (quint8(buf[0]) << 8) | quint8(buf[1]);
    if (len <= 0 || len > kMaxFrameSize) {
      sock->disconnectFromHost();
      return;
    }
    if (buf.size() < kFrameHeaderBytes + len)
      return;

    const QByteArray payload = buf.mid(kFrameHeaderBytes, len);
    buf.remove(0, kFrameHeaderBytes + len);

    auto msg = decodeFrame(payload);
    if (!msg)
      continue;

    const QString type = msg->value("type").toString();
    if (type == QLatin1String("PING")) {
      const QByteArray pong = encodeFrame(QJsonObject{{"type", "PONG"}});
      if (!pong.isEmpty())
        sock->write(pong);
      continue;
    }

    if (type == QLatin1String("LAYOUT_UPDATE")) {
      auto incoming = layoutFromJson(*msg);
      if (!incoming)
        continue;
      // When a trust store is attached, require a valid Ed25519 signature from
      // a paired device (or ourselves). This prevents spoofed device_id updates.
      if (m_trust) {
        QByteArray pubkey;
        if (incoming->updatedBy == m_self.deviceId()) {
          pubkey = QByteArray(
              reinterpret_cast<const char *>(m_self.publicKey().data()), qsizetype(m_self.publicKey().size())
          );
        } else if (const auto trusted = m_trust->find(incoming->updatedBy)) {
          pubkey = trusted->pubkey;
        } else {
          continue;
        }
        if (!DeviceIdentity::verifySignature(pubkey, canonicalLayoutBytes(*incoming), incoming->signature))
          continue;
      }
      const bool accepted = applyIncoming(*incoming);
      if (accepted) {
        // flood to other peers (skip sender to avoid echo)
        broadcast(layoutToJson(*m_layout), sock);
      } else if (m_layout && m_layout->rev > incoming->rev) {
        // we have a newer copy — feed it back so the sender converges
        const QByteArray frame = encodeFrame(layoutToJson(*m_layout));
        if (!frame.isEmpty())
          sock->write(frame);
      }
    }
  }
}

} // namespace litekvm
