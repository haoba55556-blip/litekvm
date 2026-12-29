// SPDX-FileCopyrightText: (C) 2026 LiteKVM Devs
// SPDX-License-Identifier: GPL-2.0-only
// LiteKVM cross-machine file clipboard — TCP transport for ClipFileTransfer.
//
// Spec: docs/plans/2026-08-25-litekvm-mvp.md Phase 4 Task 4.1 / 4.2
// See ClipFileService.h for the wire format and — importantly — the security
// status of the handshake (device_id + TrustStore only, channel not encrypted).
#include "ClipFileService.h"

#include "ClipRoute.h"
#include "ClipboardFileBridge.h"
#include "PairingCrypto.h"
#include "PairingService.h" // PairingService::platformString()

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMetaType>
#include <QNetworkProxy>
#include <QThread>
#include <QTimer>

#include <type_traits>
#include <utility>

namespace litekvm {

namespace {

// Handshake message family ("CALP" = clipboard application layer protocol).
// Deliberately distinct from ClipFileTransfer's CLIP_* frames: the two use
// different framings and must never be confused.
constexpr char kHelloType[] = "CALP_HELLO";
constexpr char kHelloOkType[] = "CALP_HELLO_OK";
constexpr char kHelloAuthType[] = "CALP_HELLO_AUTH";
constexpr char kHelloRejectType[] = "CALP_HELLO_REJECT";

constexpr char kCodeNotPaired[] = "NOT_PAIRED";
constexpr char kCodeBusy[] = "BUSY";
constexpr char kCodeProto[] = "PROTO";
constexpr char kCodeAuthFailed[] = "AUTH_FAILED";
constexpr int kAuthNonceBytes = 32;

constexpr int kFrameHeaderBytes = 2; // big-endian length prefix, as PairingService
constexpr int kMaxFrameSize = 64 * 1024;
constexpr int kDefaultHandshakeTimeoutMs = 10'000;
/// A refused connection keeps its socket open briefly so the peer can read the
/// reject frame before the close (closing with unread data pending would turn
/// the FIN into a RST and the peer would lose the reason).
constexpr int kBusyCloseDelayMs = 500;

QString str(const char *ascii)
{
  return QString::fromLatin1(ascii);
}

bool isType(const QJsonObject &msg, const char *asciiType)
{
  return msg.value(QStringLiteral("type")).toString() == QLatin1String(asciiType);
}

QByteArray clipAuthTranscript(
    const char *roleTag, const QString &signerDeviceId, const QByteArray &peerNonce, const QByteArray &ownNonce
)
{
  QByteArray out("litekvm-clip-auth-v1|");
  out.append(roleTag);
  out.append('|');
  out.append(signerDeviceId.toUtf8());
  out.append('|');
  out.append(peerNonce.toHex());
  out.append('|');
  out.append(ownNonce.toHex());
  return out;
}

QJsonObject helloMessage(const DeviceIdentity &self, const QByteArray &nonceC)
{
  return QJsonObject{
      {QStringLiteral("type"), str(kHelloType)},
      {QStringLiteral("proto"), ClipFileService::protocolVersion()},
      {QStringLiteral("device_id"), self.deviceId()},
      {QStringLiteral("name"), self.name()},
      {QStringLiteral("platform"), PairingService::platformString()},
      {QStringLiteral("nonce_c"), QString::fromLatin1(nonceC.toHex())},
  };
}

} // namespace

namespace {

// Run @p fn on the thread that owns the service. Callers are already on the
// wrong thread; the lambda must call back into the public method so the body
// runs once the affinity matches. Blocking so a listen()/stop() result is
// visible to the GUI before it returns. Never call this from the service
// thread, and never have @p fn block on the GUI thread (the worker would
// deadlock against this wait).
template <class F> auto onIoThread(ClipFileService *self, F fn) -> decltype(fn())
{
  using R = decltype(fn());
  if constexpr (std::is_void_v<R>) {
    QMetaObject::invokeMethod(self, std::move(fn), Qt::BlockingQueuedConnection);
    return;
  } else {
    R result{};
    QMetaObject::invokeMethod(self, [&] { result = fn(); }, Qt::BlockingQueuedConnection);
    return result;
  }
}

} // namespace

QString ClipFileService::protocolVersion()
{
  return QStringLiteral("v1");
}

QString ClipFileService::toString(Error error)
{
  switch (error) {
  case Error::None:
    return QStringLiteral("NONE");
  case Error::Listen:
    return QStringLiteral("LISTEN");
  case Error::Busy:
    return QStringLiteral("BUSY");
  case Error::NotPaired:
    return QStringLiteral("NOT_PAIRED");
  case Error::HandshakeTimeout:
    return QStringLiteral("HANDSHAKE_TIMEOUT");
  case Error::Protocol:
    return QStringLiteral("PROTO");
  case Error::Socket:
    return QStringLiteral("SOCKET");
  }
  return QStringLiteral("UNKNOWN");
}

QString ClipFileService::toString(Role role)
{
  switch (role) {
  case Role::None:
    return QStringLiteral("NONE");
  case Role::Server:
    return QStringLiteral("SERVER");
  case Role::Client:
    return QStringLiteral("CLIENT");
  }
  return QStringLiteral("UNKNOWN");
}

QByteArray ClipFileService::encodeFrame(const QJsonObject &message)
{
  const QByteArray payload = QJsonDocument(message).toJson(QJsonDocument::Compact);
  if (payload.isEmpty() || payload.size() > kMaxFrameSize)
    return {};
  QByteArray frame;
  frame.append(char((payload.size() >> 8) & 0xFF));
  frame.append(char(payload.size() & 0xFF));
  frame.append(payload);
  return frame;
}

std::optional<QJsonObject> ClipFileService::decodeFrame(const QByteArray &payload)
{
  QJsonParseError err{};
  const QJsonDocument doc = QJsonDocument::fromJson(payload, &err);
  if (err.error != QJsonParseError::NoError || !doc.isObject())
    return std::nullopt;
  return doc.object();
}

// -------------------------------------------------------------- lifecycle

ClipFileService::ClipFileService(const DeviceIdentity &self, TrustStore &trust, QObject *parent)
    : QObject(parent),
      m_self(self),
      m_trust(trust)
{
  qRegisterMetaType<ClipFileOffer>();
  qRegisterMetaType<TransferProgress>();
  qRegisterMetaType<ClipFileTransfer::Error>();

  // Parented so a later moveToThread() carries the listener and the timer.
  // A value member would stay on the thread that constructed it.
  m_server = new QTcpServer(this);
  connect(m_server, &QTcpServer::newConnection, this, &ClipFileService::onNewConnection);

  m_handshakeTimer = new QTimer(this);
  m_handshakeTimer->setSingleShot(true);
  connect(m_handshakeTimer, &QTimer::timeout, this, &ClipFileService::onHandshakeTimeout);
}

ClipFileService::~ClipFileService()
{
  // Also cancels a live transfer, which removes its ".litekvm-part" file.
  closeSession();
  if (m_server)
    m_server->close();
}

bool ClipFileService::listen(quint16 port)
{
  if (QThread::currentThread() != thread())
    return onIoThread(this, [this, port] { return listen(port); });
  if (m_socket) {
    reportError(Error::Busy, QStringLiteral("a session is already live"));
    return false;
  }
  if (m_server->isListening()) {
    reportError(Error::Busy, QStringLiteral("already listening on port %1").arg(serverPort()));
    return false;
  }
  if (!m_server->listen(QHostAddress::AnyIPv4, port)) {
    reportError(Error::Listen, QStringLiteral("listen failed on port %1: %2").arg(port).arg(m_server->errorString()));
    return false;
  }
  m_role = Role::Server;
  return true;
}

void ClipFileService::stop()
{
  if (QThread::currentThread() != thread()) {
    onIoThread(this, [this] { stop(); });
    return;
  }
  closeSession();
  m_server->close();
  m_role = Role::None;
}

bool ClipFileService::isListening() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return isListening(); });
  return m_server->isListening();
}

quint16 ClipFileService::serverPort() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return serverPort(); });
  return m_server->serverPort();
}

void ClipFileService::dropIdleSession()
{
  if (QThread::currentThread() != thread()) {
    onIoThread(this, [this] { dropIdleSession(); });
    return;
  }
  if (m_transfer && m_transfer->isActive())
    return;
  // The offer has not been written yet. Closing this socket is how a second
  // drag erased the first one before CLIP_OFFER.
  if (m_pumpingHandshake || (!m_pendingPaths.isEmpty() && m_socket != nullptr && !m_helloDone))
    return;
  if (m_socket || m_transfer)
    closeSession();
}

void ClipFileService::sendFilesTo(const QString &host, quint16 port, const QStringList &paths, const QString &intent)
{
  // Queued, not blocking. The body pumps processEvents until the handshake
  // finishes; doing that on the GUI would stall the drag, and blocking here
  // while the worker waits on the GUI for anything else would deadlock.
  // Chunk pumping stays on this thread after the call returns to the GUI.
  if (QThread::currentThread() != thread()) {
    QMetaObject::invokeMethod(
        this, [this, host, port, paths, intent] { sendFilesTo(host, port, paths, intent); }, Qt::QueuedConnection
    );
    return;
  }
  const QString wireIntent = intent.isEmpty() ? QStringLiteral("clipboard") : intent;
  if (m_pumpingHandshake) {
    ClipboardFileBridge::traceStage(
        QStringLiteral("CLIP_OFFER"),
        QStringLiteral("intent=%1 skipped handshake-in-progress paths=%2").arg(wireIntent).arg(paths.size())
    );
    return;
  }
  if (paths.isEmpty()) {
    ClipboardFileBridge::traceStage(
        QStringLiteral("CLIP_OFFER"), QStringLiteral("intent=%1 skipped no-paths-at-connect").arg(wireIntent)
    );
    reportError(Error::Protocol, QStringLiteral("sendFilesTo(): no paths given"));
    return;
  }
  // Listening is fine — the same service can reply to an incoming offer while
  // initiating an outgoing one (they use separate sockets, and the
  // m_socket/m_transfer guard above already limits concurrency).
  if (m_transfer && m_transfer->isActive()) {
    ClipboardFileBridge::traceStage(
        QStringLiteral("CLIP_OFFER"), QStringLiteral("intent=%1 skipped session-busy").arg(intent)
    );
    reportError(Error::Busy, QStringLiteral("a session is already live (one transfer at a time)"));
    return;
  }
  // A handshake that never finished (the GUI thread was inside a drag) keeps
  // the socket and every later drag logs "sending" without a CLIP_OFFER.
  if (m_socket || m_transfer) {
    ClipboardFileBridge::traceStage(
        QStringLiteral("CLIP_OFFER"), QStringLiteral("intent=%1 dropped idle session").arg(intent)
    );
    closeSession();
  }

  m_pendingPaths = paths;
  m_pendingIntent = intent.isEmpty() ? QStringLiteral("clipboard") : intent;

  auto *socket = new QTcpSocket(this);
  // 局域网直连必须绕过系统代理：Qt 默认继承 Windows 代理设置，主控端开着
  // 代理时 connectToHost() 会试图把内网 IP 也走代理，直接报 ProxyError。
  socket->setProxy(QNetworkProxy::NoProxy);
  attachSocket(socket, Role::Client);

  connect(socket, &QTcpSocket::connected, this, [this, socket] {
    if (socket != m_socket)
      return;
    sendHello(socket);
  });
  // A refused/unreachable peer never reaches connectToHost() success, and Qt
  // emits no disconnected() in that case — report it here.
  connect(socket, &QTcpSocket::errorOccurred, this, [this, socket](QAbstractSocket::SocketError) {
    if (socket != m_socket || m_helloDone)
      return;
    reportError(Error::Socket, QStringLiteral("connect to peer failed: %1").arg(socket->errorString()));
    closeSession();
  });

  ClipboardFileBridge::traceStage(
      QStringLiteral("CLIP_OFFER"), QStringLiteral("intent=%1 connecting host=%2 port=%3 paths=%4 listening=%5")
                                        .arg(m_pendingIntent, host)
                                        .arg(port)
                                        .arg(paths.size())
                                        .arg(m_server->isListening() ? 1 : 0)
  );
  // A file drag runs inside the shell's modal loop. That loop delivered the
  // "sending" timer but not this socket, so the offer was never written and
  // the handshake timer never logged. Pump until the hello finishes.
  // Set the flag before connectToHost: the connected signal can run inline.
  m_pumpingHandshake = true;
  socket->connectToHost(host, port);
  QElapsedTimer clock;
  clock.start();
  while (m_socket == socket && !m_helloDone && clock.elapsed() < m_handshakeTimeoutMs) {
    if (QCoreApplication::instance() == nullptr)
      break;
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 50);
  }
  m_pumpingHandshake = false;
  if (m_socket == socket && !m_helloDone) {
    ClipboardFileBridge::traceStage(
        QStringLiteral("CLIP_OFFER"), QStringLiteral("intent=%1 handshake-gave-up host=%2 state=%3")
                                          .arg(m_pendingIntent, host)
                                          .arg(int(socket->state()))
    );
    const bool connected = socket->state() == QAbstractSocket::ConnectedState;
    reportError(
        connected ? Error::HandshakeTimeout : Error::Socket,
        connected ? QStringLiteral("handshake did not finish with %1").arg(host)
                  : QStringLiteral("peer did not connect within %1 ms").arg(m_handshakeTimeoutMs)
    );
    closeSession();
  }
}

// ------------------------------------------------------------- settings

void ClipFileService::setIncomingDirectory(const QString &dir)
{
  if (QThread::currentThread() != thread()) {
    onIoThread(this, [this, dir] { setIncomingDirectory(dir); });
    return;
  }
  m_incomingDir = QDir::cleanPath(dir);
}

QString ClipFileService::incomingDirectory() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return incomingDirectory(); });
  return m_incomingDir;
}

void ClipFileService::setAutoAccept(bool on)
{
  if (QThread::currentThread() != thread()) {
    onIoThread(this, [this, on] { setAutoAccept(on); });
    return;
  }
  m_autoAccept = on;
}

bool ClipFileService::autoAccept() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return autoAccept(); });
  return m_autoAccept;
}

void ClipFileService::setChunkSize(int bytes)
{
  if (QThread::currentThread() != thread()) {
    onIoThread(this, [this, bytes] { setChunkSize(bytes); });
    return;
  }
  m_chunkSize = bytes;
}

int ClipFileService::chunkSize() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return chunkSize(); });
  return m_chunkSize;
}

void ClipFileService::setMaxTransferBytes(qint64 bytes)
{
  if (QThread::currentThread() != thread()) {
    onIoThread(this, [this, bytes] { setMaxTransferBytes(bytes); });
    return;
  }
  m_maxTransferBytes = bytes > 0 ? bytes : 0;
}

qint64 ClipFileService::maxTransferBytes() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return maxTransferBytes(); });
  return m_maxTransferBytes;
}

void ClipFileService::setHandshakeTimeout(int ms)
{
  if (QThread::currentThread() != thread()) {
    onIoThread(this, [this, ms] { setHandshakeTimeout(ms); });
    return;
  }
  m_handshakeTimeoutMs = ms > 0 ? ms : kDefaultHandshakeTimeoutMs;
}

int ClipFileService::handshakeTimeout() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return handshakeTimeout(); });
  return m_handshakeTimeoutMs;
}

// ----------------------------------------------------------------- status

ClipFileService::Role ClipFileService::role() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return role(); });
  return m_role;
}

bool ClipFileService::hasPeer() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return hasPeer(); });
  return m_helloDone;
}

QString ClipFileService::peerDeviceId() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return peerDeviceId(); });
  return m_peerDeviceId;
}

QString ClipFileService::peerName() const
{
  if (QThread::currentThread() != thread())
    return onIoThread(const_cast<ClipFileService *>(this), [this] { return peerName(); });
  return m_peerName;
}

bool ClipFileService::isBusy() const
{
  // Atomic so a GUI read during pump() does not wait out the high-water burst
  // and cannot deadlock against the worker.
  if (QThread::currentThread() != thread())
    return m_busy.load(std::memory_order_acquire);
  return m_transfer && m_transfer->isActive();
}

bool ClipFileService::hasSession() const
{
  if (QThread::currentThread() != thread())
    return m_sessionLive.load(std::memory_order_acquire);
  return m_socket != nullptr || m_transfer != nullptr;
}

ClipFileTransfer *ClipFileService::transfer() const
{
  if (QThread::currentThread() != thread())
    return nullptr;
  return m_transfer;
}

// ------------------------------------------------------------- receiver side

void ClipFileService::acceptOffer(qint64 resumeFrom)
{
  if (QThread::currentThread() != thread()) {
    onIoThread(this, [this, resumeFrom] { acceptOffer(resumeFrom); });
    return;
  }
  if (m_transfer)
    m_transfer->acceptOffer(resumeFrom);
  publishSessionFlags();
}

void ClipFileService::rejectOffer(const QString &reason)
{
  if (QThread::currentThread() != thread()) {
    onIoThread(this, [this, reason] { rejectOffer(reason); });
    return;
  }
  if (m_transfer)
    m_transfer->rejectOffer(reason);
  publishSessionFlags();
}

void ClipFileService::cancel()
{
  if (QThread::currentThread() != thread()) {
    onIoThread(this, [this] { cancel(); });
    return;
  }
  if (m_transfer)
    m_transfer->cancel();
  publishSessionFlags();
}

// ---------------------------------------------------------------- server side

void ClipFileService::onNewConnection()
{
  while (m_server->hasPendingConnections()) {
    QTcpSocket *socket = m_server->nextPendingConnection();
    if (!socket)
      continue;
    if (m_socket) {
      refuseBusy(socket);
      continue;
    }
    attachSocket(socket, Role::Server);
    // Symmetric verification, asymmetric traffic: the initiator greets and the
    // listener answers with CALP_HELLO_OK.
  }
}

void ClipFileService::refuseBusy(QTcpSocket *socket)
{
  connect(socket, &QTcpSocket::readyRead, socket, [socket] { socket->readAll(); }); // drain -> clean FIN
  connect(socket, &QTcpSocket::disconnected, socket, &QTcpSocket::deleteLater);
  sendJson(
      socket,
      QJsonObject{
          {QStringLiteral("type"), str(kHelloRejectType)},
          {QStringLiteral("code"), str(kCodeBusy)},
          {QStringLiteral("proto"), protocolVersion()}
      }
  );
  QTimer::singleShot(kBusyCloseDelayMs, socket, [socket] {
    if (socket->state() != QAbstractSocket::UnconnectedState)
      socket->disconnectFromHost();
  });
}

void ClipFileService::onHandshakeTimeout()
{
  if (m_helloDone || !m_socket)
    return;
  if (m_socket->state() == QAbstractSocket::ConnectedState) {
    reportError(
        Error::HandshakeTimeout, QStringLiteral("no CALP_HELLO from %1 within %2 ms")
                                     .arg(m_socket->peerAddress().toString())
                                     .arg(m_handshakeTimeoutMs)
    );
  } else {
    reportError(Error::Socket, QStringLiteral("peer did not connect within %1 ms").arg(m_handshakeTimeoutMs));
  }
  closeSession();
}

void ClipFileService::onSocketDisconnected()
{
  auto *socket = qobject_cast<QTcpSocket *>(sender());
  if (!socket || socket != m_socket) {
    if (socket)
      socket->deleteLater();
    return;
  }
  closeSession();
}

// ---------------------------------------------------------------- handshake

void ClipFileService::onSocketReadyRead()
{
  auto *socket = qobject_cast<QTcpSocket *>(sender());
  if (!socket || socket != m_socket)
    return;

  m_buffer.append(socket->readAll());

  // The handshake is one request and one answer, so at most a couple of tiny
  // frames are ever parsed here. Once completeHandshake() has run, the socket
  // belongs to ClipFileTransfer and this loop must not touch it again.
  while (socket == m_socket && !m_helloDone) {
    if (m_buffer.size() < kFrameHeaderBytes)
      return; // wait for the length prefix

    const int payloadLen = (quint8(m_buffer.at(0)) << 8) | quint8(m_buffer.at(1));
    if (payloadLen < 1 || payloadLen > kMaxFrameSize) {
      reportError(Error::Protocol, QStringLiteral("bad handshake frame length %1").arg(payloadLen));
      closeSession();
      return;
    }
    if (m_buffer.size() < kFrameHeaderBytes + payloadLen)
      return; // wait for the rest of the frame

    const QByteArray payload = m_buffer.mid(kFrameHeaderBytes, payloadLen);
    m_buffer.remove(0, kFrameHeaderBytes + payloadLen);

    const auto msg = decodeFrame(payload);
    if (!msg) {
      reportError(Error::Protocol, QStringLiteral("handshake frame is not a JSON object"));
      closeSession();
      return;
    }

    handleHandshakeMessage(socket, *msg);
  }
}

void ClipFileService::attachSocket(QTcpSocket *socket, Role role)
{
  m_socket = socket;
  m_role = role;
  m_buffer.clear();
  m_helloDone = false;
  m_awaitingClientAuth = false;
  m_clientNonce.clear();
  m_serverNonce.clear();
  m_peerDeviceId.clear();
  m_peerName.clear();

  // Tune TCP/25903 for bulk media transfer over jittery Wi-Fi: larger OS
  // send/receive windows keep the pipe full, and LowDelay keeps control ACKs
  // (CLIP_ACCEPT / CLIP_DONE) snappy.
  constexpr int kSocketBufferBytes = 2 * 1024 * 1024;
  socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
  socket->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, kSocketBufferBytes);
  socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, kSocketBufferBytes);

  socket->setParent(this);
  connect(socket, &QTcpSocket::readyRead, this, &ClipFileService::onSocketReadyRead);
  connect(socket, &QTcpSocket::disconnected, this, &ClipFileService::onSocketDisconnected);

  // Covers both "connect to the peer" and "peer answered CALP_HELLO".
  m_handshakeTimer->start(m_handshakeTimeoutMs);
  publishSessionFlags();
}

void ClipFileService::sendHello(QTcpSocket *socket)
{
  m_clientNonce = randomNonce(kAuthNonceBytes);
  if (m_clientNonce.size() != kAuthNonceBytes) {
    reportError(Error::Socket, QStringLiteral("failed to generate auth nonce"));
    closeSession();
    return;
  }
  sendJson(socket, helloMessage(m_self, m_clientNonce));
}

void ClipFileService::sendJson(QTcpSocket *socket, const QJsonObject &message)
{
  if (!socket || socket->state() != QAbstractSocket::ConnectedState)
    return;
  const QByteArray frame = encodeFrame(message);
  if (!frame.isEmpty())
    socket->write(frame);
}

void ClipFileService::handleHandshakeMessage(QTcpSocket *socket, const QJsonObject &msg)
{
  if (msg.value(QStringLiteral("type")).toString().isEmpty()) {
    reportError(Error::Protocol, QStringLiteral("handshake frame without a type"));
    closeSession();
    return;
  }

  if (isType(msg, kHelloRejectType)) {
    const QString code = msg.value(QStringLiteral("code")).toString();
    Error error = Error::Protocol;
    if (code == QLatin1String(kCodeNotPaired))
      error = Error::NotPaired;
    else if (code == QLatin1String(kCodeBusy))
      error = Error::Busy;
    reportError(error, QStringLiteral("handshake rejected by peer: %1").arg(code));
    closeSession();
    return;
  }

  const QString proto = msg.value(QStringLiteral("proto")).toString();
  if (proto != protocolVersion()) {
    rejectHandshake(socket, Error::Protocol, kCodeProto);
    return;
  }

  // Mutual Ed25519 challenge-response handshake:
  //   1. client -> server: CALP_HELLO      (device_id, nonce_c)
  //   2. server -> client: CALP_HELLO_OK   (device_id, nonce_s, sig_s)
  //   3. client -> server: CALP_HELLO_AUTH (sig_c)
  // Both sides verify the signature against TrustEntry::pubkey before handing
  // the socket to ClipFileTransfer. (Payload confidentiality still awaits TLS.)
  if (m_role == Role::Server) {
    if (m_awaitingClientAuth) {
      if (!isType(msg, kHelloAuthType)) {
        reportError(Error::Protocol, QStringLiteral("expected CALP_HELLO_AUTH from the connecting peer"));
        closeSession();
        return;
      }
      const auto trusted = m_trust.find(m_peerDeviceId);
      if (!trusted) {
        rejectHandshake(socket, Error::NotPaired, kCodeNotPaired, m_peerDeviceId);
        return;
      }
      const QByteArray sigC = QByteArray::fromBase64(msg.value(QStringLiteral("sig_c")).toString().toUtf8());
      const QByteArray transcript = clipAuthTranscript("cli", m_peerDeviceId, m_serverNonce, m_clientNonce);
      if (!DeviceIdentity::verifySignature(trusted->pubkey, transcript, sigC)) {
        rejectHandshake(socket, Error::NotPaired, kCodeAuthFailed, m_peerDeviceId);
        return;
      }
      m_awaitingClientAuth = false;
      notePeerSeen(m_peerDeviceId, socket->peerAddress());
      completeHandshake();
      return;
    }

    if (!isType(msg, kHelloType)) {
      reportError(Error::Protocol, QStringLiteral("expected CALP_HELLO from the connecting peer"));
      closeSession();
      return;
    }

    const QString deviceId = msg.value(QStringLiteral("device_id")).toString();
    const auto trusted = deviceId.isEmpty() ? std::nullopt : m_trust.find(deviceId);
    if (!trusted) {
      rejectHandshake(socket, Error::NotPaired, kCodeNotPaired, deviceId);
      return;
    }

    const QByteArray nonceC = QByteArray::fromHex(msg.value(QStringLiteral("nonce_c")).toString().toUtf8());
    if (nonceC.size() != kAuthNonceBytes) {
      rejectHandshake(socket, Error::Protocol, kCodeAuthFailed, deviceId);
      return;
    }

    const QByteArray nonceS = randomNonce(kAuthNonceBytes);
    if (nonceS.size() != kAuthNonceBytes) {
      reportError(Error::Socket, QStringLiteral("failed to generate server auth nonce"));
      closeSession();
      return;
    }
    const QByteArray sigS = m_self.sign(clipAuthTranscript("srv", m_self.deviceId(), nonceC, nonceS));
    if (sigS.size() != 64) {
      reportError(Error::Socket, QStringLiteral("failed to sign server auth challenge"));
      closeSession();
      return;
    }

    m_peerDeviceId = deviceId;
    m_peerName = msg.value(QStringLiteral("name")).toString();
    m_clientNonce = nonceC;
    m_serverNonce = nonceS;
    m_awaitingClientAuth = true;

    sendJson(
        socket,
        QJsonObject{
            {QStringLiteral("type"), str(kHelloOkType)},
            {QStringLiteral("proto"), protocolVersion()},
            {QStringLiteral("device_id"), m_self.deviceId()},
            {QStringLiteral("name"), m_self.name()},
            {QStringLiteral("platform"), PairingService::platformString()},
            {QStringLiteral("nonce_s"), QString::fromLatin1(nonceS.toHex())},
            {QStringLiteral("sig_s"), QString::fromLatin1(sigS.toBase64())},
        }
    );
    return;
  }

  // client role: the peer must have accepted *our* CALP_HELLO and proved its key
  if (!isType(msg, kHelloOkType)) {
    reportError(Error::Protocol, QStringLiteral("expected CALP_HELLO_OK from the listening peer"));
    closeSession();
    return;
  }

  const QString deviceId = msg.value(QStringLiteral("device_id")).toString();
  const auto trusted = deviceId.isEmpty() ? std::nullopt : m_trust.find(deviceId);
  if (!trusted) {
    rejectHandshake(socket, Error::NotPaired, kCodeNotPaired, deviceId);
    return;
  }

  const QByteArray nonceS = QByteArray::fromHex(msg.value(QStringLiteral("nonce_s")).toString().toUtf8());
  const QByteArray sigS = QByteArray::fromBase64(msg.value(QStringLiteral("sig_s")).toString().toUtf8());
  if (nonceS.size() != kAuthNonceBytes ||
      !DeviceIdentity::verifySignature(
          trusted->pubkey, clipAuthTranscript("srv", deviceId, m_clientNonce, nonceS), sigS
      )) {
    rejectHandshake(socket, Error::NotPaired, kCodeAuthFailed, deviceId);
    return;
  }

  const QByteArray sigC = m_self.sign(clipAuthTranscript("cli", m_self.deviceId(), nonceS, m_clientNonce));
  if (sigC.size() != 64) {
    reportError(Error::Socket, QStringLiteral("failed to sign client auth proof"));
    closeSession();
    return;
  }

  m_peerDeviceId = deviceId;
  m_peerName = msg.value(QStringLiteral("name")).toString();
  m_serverNonce = nonceS;
  notePeerSeen(deviceId, socket->peerAddress());

  sendJson(
      socket,
      QJsonObject{
          {QStringLiteral("type"), str(kHelloAuthType)},
          {QStringLiteral("proto"), protocolVersion()},
          {QStringLiteral("sig_c"), QString::fromLatin1(sigC.toBase64())},
      }
  );
  completeHandshake();
}

void ClipFileService::completeHandshake()
{
  if (m_helloDone || !m_socket)
    return;

  // With the 3-step mutual auth handshake, the client may legitimately send
  // CLIP_OFFER immediately after CALP_HELLO_AUTH so both arrive in one read.
  // Forward any already-buffered bytes straight into ClipFileTransfer after
  // it attaches to the socket.
  const QByteArray pipelined = std::move(m_buffer);
  m_buffer.clear();

  QTcpSocket *socket = m_socket;
  m_handshakeTimer->stop();
  disconnect(socket, &QTcpSocket::readyRead, this, &ClipFileService::onSocketReadyRead);
  m_helloDone = true;

  Q_EMIT peerConnected(m_peerDeviceId);
  startTransfer();
  if (m_transfer && !pipelined.isEmpty())
    m_transfer->feedBytes(pipelined);
}

void ClipFileService::notePeerSeen(const QString &deviceId, const QHostAddress &address)
{
  // Keep the trusted entry's informational fields fresh (spec §6: reconnect
  // trusts device_id, the address is a hint only).
  const auto existing = m_trust.find(deviceId);
  if (existing) {
    TrustEntry updated = *existing;
    updated.lastSeen = QDateTime::currentDateTimeUtc();
    const QString normalized = DiscoveryService::normalizeHost(address.toString());
    updated.lastAddr = normalized.isEmpty() ? address.toString() : normalized;
    // Pairing stored the peer as "this-device". The handshake name is the
    // other computer; keep it so the next drag does not offer to this machine.
    if (isPlaceholderPeerName(updated.name) && !isPlaceholderPeerName(m_peerName) &&
        m_peerName.compare(m_self.name(), Qt::CaseInsensitive) != 0) {
      updated.name = m_peerName;
    }
    m_trust.upsert(updated);
  }
}

void ClipFileService::rejectHandshake(QTcpSocket *socket, Error error, const char *code, const QString &claimedDeviceId)
{
  sendJson(
      socket,
      QJsonObject{
          {QStringLiteral("type"), str(kHelloRejectType)},
          {QStringLiteral("code"), str(code)},
          {QStringLiteral("proto"), protocolVersion()}
      }
  );
  if (error == Error::NotPaired) {
    reportError(
        error,
        QStringLiteral("peer %1 failed paired-device Ed25519 authentication (%2)")
            .arg(claimedDeviceId.isEmpty() ? QStringLiteral("<no device_id>") : claimedDeviceId.left(8), str(code))
    );
  } else {
    reportError(error, QStringLiteral("handshake refused (%1)").arg(str(code)));
  }

  // Stop parsing, then disconnectFromHost() drains the reject frame before the
  // socket closes (abort() would drop it, leaving the peer with a bare RST).
  closeSession();
}

// ---------------------------------------------------------------- transfer

void ClipFileService::startTransfer()
{
  if (!m_socket)
    return;

  auto *transfer = new ClipFileTransfer(m_socket, this);
  m_transfer = transfer;
  transfer->setIncomingDirectory(
      m_incomingDir.isEmpty() ? ClipFileTransfer::defaultIncomingDirectory() : m_incomingDir
  );
  transfer->setAutoAccept(m_autoAccept);
  if (m_chunkSize > 0)
    transfer->setChunkSize(m_chunkSize);
  if (m_maxTransferBytes > 0)
    transfer->setMaxTransferBytes(m_maxTransferBytes);

  forwardTransferSignals(transfer);

  if (m_pendingPaths.isEmpty()) {
    if (m_role == Role::Client) {
      ClipboardFileBridge::traceStage(
          QStringLiteral("CLIP_OFFER"), QStringLiteral("skipped no-pending-paths role=%1").arg(toString(m_role))
      );
    }
    publishSessionFlags();
    return;
  }
  if (m_role != Role::Client) {
    // Listening left the role as Server. The paths were staged by sendFilesTo,
    // so this socket is still the sender.
    ClipboardFileBridge::traceStage(
        QStringLiteral("CLIP_OFFER"), QStringLiteral("intent=%1 role=%2 sending-anyway paths=%3")
                                          .arg(m_pendingIntent, toString(m_role))
                                          .arg(m_pendingPaths.size())
    );
  }
  const QStringList paths = m_pendingPaths;
  m_pendingPaths.clear();
  transfer->setOutgoingIntent(m_pendingIntent);
  transfer->sendLocalPaths(paths);
  publishSessionFlags();
}

void ClipFileService::forwardTransferSignals(ClipFileTransfer *transfer)
{
  connect(transfer, &ClipFileTransfer::offerReceived, this, [this](const ClipFileOffer &offer) {
    // OfferReceived is active. Publish before the GUI slot runs so isBusy()
    // is already true when the prompt (or auto-accept) calls back.
    publishSessionFlags();
    Q_EMIT offerReceived(offer);
  });
  connect(transfer, &ClipFileTransfer::progressChanged, this, &ClipFileService::progressChanged);
  connect(transfer, &ClipFileTransfer::entryCompleted, this, &ClipFileService::entryCompleted);

  // A session carries exactly one transfer: every terminal state tears the
  // session down (which cancels the transfer and removes its ".litekvm-part").
  connect(
      transfer, &ClipFileTransfer::transferCompleted, this,
      [this](const QStringList &localPaths, const QString &transferId) {
        Q_EMIT transferCompleted(localPaths, transferId);
        closeSession();
      }
  );
  connect(transfer, &ClipFileTransfer::transferCancelled, this, [this](const QString &transferId) {
    Q_EMIT transferCancelled(transferId);
    closeSession();
  });
  connect(
      transfer, &ClipFileTransfer::transferFailed, this,
      [this](ClipFileTransfer::Error error, const QString &detail) {
        // Already reported through transferFailed(); no extra errorOccurred().
        Q_EMIT transferFailed(error, detail);
        closeSession();
      }
  );
}

// ----------------------------------------------------------------- cleanup

void ClipFileService::closeSession()
{
  if (m_closing)
    return; // cancel() below re-enters through transferCancelled()
  m_closing = true;

  const bool hadPeer = m_helloDone;

  // Drop the state first: any signal emitted from here on must not re-enter.
  QTcpSocket *socket = m_socket;
  ClipFileTransfer *transfer = m_transfer;
  m_socket = nullptr;
  m_transfer = nullptr;
  m_handshakeTimer->stop();
  m_buffer.clear();
  m_helloDone = false;
  m_pendingPaths.clear();
  m_peerDeviceId.clear();
  m_peerName.clear();

  if (transfer) {
    // cancel() tells the peer and removes the half-written ".litekvm-part".
    // deleteLater(), never delete: cancel() may be emitting right now.
    transfer->cancel();
    transfer->deleteLater();
  }

  if (socket) {
    // Flush before dropping the socket: a terminal control frame
    // (CALP_HELLO_REJECT / CLIP_DONE / ...) just written sits in Qt's
    // internal buffer, and deleteLater() below would abort() and drop it.
    socket->flush();
    socket->disconnect(this); // stop our own handlers before dropping it
    if (socket->state() != QAbstractSocket::UnconnectedState)
      socket->disconnectFromHost(); // drains pending frames before closing
    socket->deleteLater();
  }

  m_closing = false;
  publishSessionFlags();

  if (hadPeer)
    Q_EMIT peerDisconnected();
}

void ClipFileService::publishSessionFlags()
{
  m_busy.store(m_transfer && m_transfer->isActive(), std::memory_order_release);
  m_sessionLive.store(m_socket != nullptr || m_transfer != nullptr, std::memory_order_release);
}

void ClipFileService::reportError(Error error, const QString &detail)
{
  const QString message = QStringLiteral("%1: %2").arg(toString(error), detail);
  ClipboardFileBridge::traceStage(QStringLiteral("clip-error"), message);
  Q_EMIT errorOccurred(message);
}

} // namespace litekvm
