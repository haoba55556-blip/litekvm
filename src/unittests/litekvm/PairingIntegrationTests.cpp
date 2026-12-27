// SPDX-FileCopyrightText: (C) 2026 LiteKVM Devs
// SPDX-License-Identifier: GPL-2.0-only
// Integration test: two real PairingService instances (server B + client A)
// pair over loopback TCP using the spec §4 message flow.
#include "../../lib/litekvm/DeviceIdentity.h"
#include "../../lib/litekvm/PairingService.h"
#include "../../lib/litekvm/TrustStore.h"

#include <QElapsedTimer>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QtTest>

using namespace litekvm;

class PairingIntegrationTests : public QObject
{
  Q_OBJECT

  // helper: create isolated identity+store
  struct Node
  {
    QTemporaryDir dir;
    std::optional<DeviceIdentity> identity;
    std::unique_ptr<TrustStore> store;

    bool init()
    {
      identity = DeviceIdentity::loadOrCreate(dir.path() + "/id.json");
      if (!identity)
        return false;
      store = std::make_unique<TrustStore>(dir.path() + "/trust.json");
      return true;
    }
  };

private Q_SLOTS:

  void fullPairingHandshakeOverLoopback()
  {
    Node serverNode, clientNode;
    QVERIFY(serverNode.init());
    QVERIFY(clientNode.init());

    PairingService server(*serverNode.identity, *serverNode.store);
    PairingService client(*clientNode.identity, *clientNode.store);
    QVERIFY(server.listen(35901)); // test-only port to avoid colliding with a running LiteKVM instance

    // captured signals
    QString challengeCode;
    QString challengePeerName;
    connect(&client, &PairingService::pairChallenge, [&](const QString &name, const QString &, const QString &code) {
      challengePeerName = name;
      challengeCode = code;
      // simulate the user typing the code shown on the server screen
      client.submitPairCode(code);
    });

    QSemaphore succeeded;
    QString pairedIdOnClient;
    connect(&client, &PairingService::pairingSucceeded, [&](const QString &deviceId, const QString &) {
      pairedIdOnClient = deviceId;
      succeeded.release();
    });
    QString pairedIdOnServer;
    QSemaphore serverSucceeded;
    connect(&server, &PairingService::pairingSucceeded, [&](const QString &deviceId, const QString &) {
      pairedIdOnServer = deviceId;
      serverSucceeded.release();
    });

    PairingService::Error clientError = PairingService::Error::Timeout;
    QSemaphore failed;
    connect(&client, &PairingService::pairingFailed, [&](PairingService::Error e) {
      clientError = e;
      failed.release();
    });

    DiscoveredPeer target;
    target.deviceId = serverNode.identity->deviceId();
    target.name = serverNode.identity->name();
    target.host = QStringLiteral("127.0.0.1");
    target.port = 35901;
    client.pairWith(target);

    // spin the event loop while background signals fire
    QElapsedTimer timer;
    timer.start();
    while (!succeeded.available() && timer.elapsed() < 10000)
      QTest::qWait(100);
    QVERIFY(succeeded.available() > 0);

    // both sides now trust each other
    QVERIFY(clientNode.store->contains(serverNode.identity->deviceId()));
    QVERIFY(serverNode.store->contains(clientNode.identity->deviceId()));
    QCOMPARE(pairedIdOnClient, serverNode.identity->deviceId());
    QCOMPARE(pairedIdOnServer, clientNode.identity->deviceId());
    QCOMPARE(serverNode.store->find(clientNode.identity->deviceId())->name, clientNode.identity->name());
    QCOMPARE(clientNode.store->find(serverNode.identity->deviceId())->name, serverNode.identity->name());
  }

  void wrongCodeFailsAndCounts()
  {
    Node serverNode, clientNode;
    QVERIFY(serverNode.init());
    QVERIFY(clientNode.init());

    PairingService server(*serverNode.identity, *serverNode.store);
    PairingService client(*clientNode.identity, *clientNode.store);
    QVERIFY(server.listen(35902));

    QSemaphore challengeSeen;
    connect(&client, &PairingService::pairChallenge, [&] { challengeSeen.release(); });

    QSemaphore wrongReported;
    connect(&client, &PairingService::pairingFailed, [&](PairingService::Error e) {
      if (e == PairingService::Error::WrongCode)
        wrongReported.release();
    });

    DiscoveredPeer target;
    target.deviceId = serverNode.identity->deviceId();
    target.host = QStringLiteral("127.0.0.1");
    target.port = 35902;
    client.pairWith(target);
    QElapsedTimer t1;
    t1.start();
    while (challengeSeen.available() == 0 && t1.elapsed() < 10000)
      QTest::qWait(100);
    QVERIFY(challengeSeen.available() > 0);

    // submit a definitely-wrong code
    client.submitPairCode(QStringLiteral("000000"));
    QElapsedTimer t2;
    t2.start();
    while (wrongReported.available() == 0 && t2.elapsed() < 10000)
      QTest::qWait(100);
    QVERIFY(wrongReported.available() > 0);

    // trust must NOT have been established
    QVERIFY(!serverNode.store->contains(clientNode.identity->deviceId()));
    QVERIFY(!clientNode.store->contains(serverNode.identity->deviceId()));

    client.cancelPairing();
  }

  void rateLimitAfterFiveBadAttempts()
  {
    Node serverNode, clientNode;
    QVERIFY(serverNode.init());
    QVERIFY(clientNode.init());

    PairingService server(*serverNode.identity, *serverNode.store);
    PairingService client(*clientNode.identity, *clientNode.store);
    QVERIFY(server.listen(35903));

    QSemaphore challengeSeen;
    connect(&client, &PairingService::pairChallenge, [&] { challengeSeen.release(); });

    PairingService::Error lastError = PairingService::Error::Timeout;
    QSemaphore errorSeen;
    connect(&client, &PairingService::pairingFailed, [&](PairingService::Error e) {
      lastError = e;
      errorSeen.release();
    });

    DiscoveredPeer target;
    target.deviceId = serverNode.identity->deviceId();
    target.host = QStringLiteral("127.0.0.1");
    target.port = 35903;
    client.pairWith(target);
    QElapsedTimer t1;
    t1.start();
    while (challengeSeen.available() == 0 && t1.elapsed() < 10000)
      QTest::qWait(100);
    QVERIFY(challengeSeen.available() > 0);

    // five bad attempts -> sixth interaction must be RATE_LIMITED
    for (int i = 0; i < 5; ++i) {
      client.submitPairCode(QStringLiteral("000000"));
      QElapsedTimer tw;
      tw.start();
      while (errorSeen.available() == 0 && tw.elapsed() < 10000)
        QTest::qWait(100);
      QVERIFY(errorSeen.available() > 0);
    }

    // after lockout the server rejects new sessions with RATE_LIMITED
    DiscoveredPeer again = target;
    PairingService freshClient(*clientNode.identity, *clientNode.store);
    QSemaphore rateLimited;
    connect(&freshClient, &PairingService::pairingFailed, [&](PairingService::Error e) {
      if (e == PairingService::Error::RateLimited)
        rateLimited.release();
    });
    freshClient.pairWith(again);
    QElapsedTimer t3;
    t3.start();
    while (rateLimited.available() == 0 && t3.elapsed() < 10000)
      QTest::qWait(100);
    QVERIFY(rateLimited.available() > 0);
  }

  void challengeDoesNotLeakPinOverWire()
  {
    Node serverNode, clientNode;
    QVERIFY(serverNode.init());
    QVERIFY(clientNode.init());

    PairingService server(*serverNode.identity, *serverNode.store);
    QVERIFY(server.listen(35904));

    QString serverLocalCode;
    connect(&server, &PairingService::pairingCodeReady, [&](const QString &, const QString &code) {
      serverLocalCode = code;
    });

    QTcpSocket raw;
    raw.connectToHost(QStringLiteral("127.0.0.1"), 35904);
    QVERIFY(raw.waitForConnected(5000));

    const QByteArray nonce = randomNonce(32);
    const QJsonObject req{
        {"type", "PAIR_REQUEST"},
        {"proto", "v1"},
        {"nonce_a", QString::fromUtf8(nonce.toHex())},
        {"fp_a", clientNode.identity->fingerprint()},
        {"device_id", clientNode.identity->deviceId()},
    };
    const QByteArray payload = QJsonDocument(req).toJson(QJsonDocument::Compact);
    QByteArray frame;
    frame.append(char((payload.size() >> 8) & 0xFF));
    frame.append(char(payload.size() & 0xFF));
    frame.append(payload);
    raw.write(frame);
    raw.flush();

    QElapsedTimer timer;
    timer.start();
    while (raw.bytesAvailable() < 2 && timer.elapsed() < 5000)
      QTest::qWait(20);
    QVERIFY(raw.bytesAvailable() >= 2);
    const QByteArray hdr = raw.read(2);
    const int len = (quint8(hdr[0]) << 8) | quint8(hdr[1]);
    while (raw.bytesAvailable() < len && timer.elapsed() < 5000)
      QTest::qWait(20);
    const QJsonObject reply = QJsonDocument::fromJson(raw.read(len)).object();
    QCOMPARE(reply.value("type").toString(), QStringLiteral("PAIR_CHALLENGE"));
    QVERIFY(!reply.contains("code"));
    QCOMPARE(serverLocalCode.size(), 6);
  }

  void disconnectClearsActivePeerAndReconnectCannotBypassRateLimit()
  {
    Node serverNode, clientNode;
    QVERIFY(serverNode.init());
    QVERIFY(clientNode.init());

    PairingService server(*serverNode.identity, *serverNode.store);
    QVERIFY(server.listen(35905));

    // Client 1 starts pairing and disconnects mid-flight -> server must not stay BUSY
    {
      PairingService c1(*clientNode.identity, *clientNode.store);
      QSemaphore challengeSeen;
      connect(&c1, &PairingService::pairChallenge, [&] { challengeSeen.release(); });
      DiscoveredPeer target;
      target.deviceId = serverNode.identity->deviceId();
      target.host = QStringLiteral("127.0.0.1");
      target.port = 35905;
      c1.pairWith(target);
      QElapsedTimer t;
      t.start();
      while (challengeSeen.available() == 0 && t.elapsed() < 5000)
        QTest::qWait(20);
      QVERIFY(challengeSeen.available() > 0);
      c1.cancelPairing();
      QTest::qWait(100);
    }

    // Reconnecting across separate sockets still counts toward the 5-attempt lockout
    bool sawRateLimited = false;
    for (int i = 0; i < 6 && !sawRateLimited; ++i) {
      PairingService c(*clientNode.identity, *clientNode.store);
      QSemaphore gotChallenge;
      QSemaphore gotFailure;
      PairingService::Error err = PairingService::Error::Timeout;
      connect(&c, &PairingService::pairChallenge, [&] { gotChallenge.release(); });
      connect(&c, &PairingService::pairingFailed, [&](PairingService::Error e) {
        err = e;
        gotFailure.release();
      });

      DiscoveredPeer target;
      target.deviceId = serverNode.identity->deviceId();
      target.host = QStringLiteral("127.0.0.1");
      target.port = 35905;
      c.pairWith(target);

      QElapsedTimer t;
      t.start();
      while (!gotChallenge.available() && !gotFailure.available() && t.elapsed() < 5000)
        QTest::qWait(20);
      if (gotFailure.available()) {
        QVERIFY2(err != PairingService::Error::Busy, "server stuck in BUSY after disconnect");
        if (err == PairingService::Error::RateLimited)
          sawRateLimited = true;
        break;
      }
      QVERIFY(gotChallenge.available() > 0);
      c.submitPairCode(QStringLiteral("000000"));
      t.restart();
      while (!gotFailure.available() && t.elapsed() < 5000)
        QTest::qWait(20);
      QVERIFY(gotFailure.available() > 0);
      QVERIFY2(err != PairingService::Error::Busy, "server stuck in BUSY after disconnect");
      if (err == PairingService::Error::RateLimited)
        sawRateLimited = true;
    }
    QVERIFY(sawRateLimited);
  }
};

QTEST_MAIN(PairingIntegrationTests)
#include "PairingIntegrationTests.moc"
