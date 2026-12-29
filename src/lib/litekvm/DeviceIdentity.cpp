// SPDX-FileCopyrightText: (C) 2026 LiteKVM Devs
// SPDX-License-Identifier: GPL-2.0-only
// LiteKVM device identity — Ed25519 keypair, persistent device_id, fingerprint.
//
// Spec: docs/discovery-pairing-spec.md §2 (litekvm-design repo)
#include "DeviceIdentity.h"

#include "ClipRoute.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSaveFile>
#include <QSettings>
#include <QSysInfo>
#include <QtGlobal>

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <array>

#if defined(Q_OS_WIN)
// clang-format off
#include <windows.h>
#include <wincrypt.h>
// clang-format on
#endif

namespace litekvm {

namespace {

QByteArray signKeypath()
{
  // Windows: %APPDATA%/LiteKVM; others: ~/.config/LiteKVM (Qt default org/app)
#if defined(Q_OS_WIN)
  const QString base = qEnvironmentVariable("APPDATA");
  return QString("%1/LiteKVM/identity.json").arg(base).toUtf8();
#else
  const QString base = qEnvironmentVariable("XDG_CONFIG_HOME", QDir::homePath() + "/.config");
  return QString("%1/LiteKVM/identity.json").arg(base).toUtf8();
#endif
}

QByteArray b64(const uint8_t *data, size_t len)
{
  return QByteArray(reinterpret_cast<const char *>(data), int(len)).toBase64();
}

bool unB64(const QString &in, uint8_t *out, size_t expect)
{
  const QByteArray raw = QByteArray::fromBase64(in.toUtf8());
  if (raw.size() != int(expect))
    return false;
  memcpy(out, raw.constData(), expect);
  return true;
}

#if defined(Q_OS_WIN)
QByteArray protectWithDpapi(const QByteArray &plaintext)
{
  if (plaintext.isEmpty())
    return {};
  DATA_BLOB in{};
  in.pbData = reinterpret_cast<BYTE *>(const_cast<char *>(plaintext.constData()));
  in.cbData = DWORD(plaintext.size());
  DATA_BLOB out{};
  if (!CryptProtectData(&in, L"LiteKVM Identity Key", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
    return {};
  QByteArray wrapped(reinterpret_cast<const char *>(out.pbData), qsizetype(out.cbData));
  LocalFree(out.pbData);
  return wrapped;
}

QByteArray unprotectWithDpapi(const QByteArray &ciphertext)
{
  if (ciphertext.isEmpty())
    return {};
  DATA_BLOB in{};
  in.pbData = reinterpret_cast<BYTE *>(const_cast<char *>(ciphertext.constData()));
  in.cbData = DWORD(ciphertext.size());
  DATA_BLOB out{};
  if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
    return {};
  QByteArray plain(reinterpret_cast<const char *>(out.pbData), qsizetype(out.cbData));
  LocalFree(out.pbData);
  return plain;
}
#endif

struct KeyPair
{
  std::array<uint8_t, 32> pub{};
  std::array<uint8_t, 64> priv{}; // seed(32) + pubkey(32) as in RFC8032 private form used by OpenSSL
};

bool generateKeyPair(KeyPair &kp)
{
  EVP_PKEY *pkey = nullptr;
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
  if (!ctx)
    return false;
  bool ok = EVP_PKEY_keygen_init(ctx) == 1 && EVP_PKEY_generate(ctx, &pkey) == 1;
  EVP_PKEY_CTX_free(ctx);
  if (!ok || !pkey)
    return false;

  size_t pubLen = kp.pub.size();
  size_t privLen = kp.priv.size();
  ok = EVP_PKEY_get_raw_public_key(pkey, kp.pub.data(), &pubLen) == 1 && pubLen == kp.pub.size() &&
       EVP_PKEY_get_raw_private_key(pkey, kp.priv.data(), &privLen) == 1 && privLen == 32 /*seed*/;
  // NOTE: raw private key of ED25519 in OpenSSL is the 32-byte seed; we store
  // it in the first half and leave the second half zero-filled (unused).
  EVP_PKEY_free(pkey);
  return ok;
}

} // namespace

QString DeviceIdentity::deviceIdFromPubkey(const uint8_t *pub, size_t len)
{
  uint8_t hash[SHA256_DIGEST_LENGTH];
  SHA256(pub, len, hash);
  QByteArray hex = QByteArray(reinterpret_cast<char *>(hash), 16).toHex();
  return QString::fromLatin1(hex);
}

QString DeviceIdentity::fingerprintFromPubkey(const uint8_t *pub, size_t len)
{
  uint8_t hash[SHA256_DIGEST_LENGTH];
  SHA256(pub, len, hash);
  return QString::fromLatin1(QByteArray(reinterpret_cast<char *>(hash), 8).toHex());
}

std::optional<DeviceIdentity> DeviceIdentity::loadOrCreate(const QString &storageDirOverride)
{
  const QString dir = storageDirOverride.isEmpty() ? QString::fromUtf8(signKeypath()) : storageDirOverride;
  QFile file(dir);

  DeviceIdentity id;
  id.m_storagePath = dir;

  if (file.exists() && file.open(QIODevice::ReadOnly)) {
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    file.close();
    const QJsonObject obj = (err.error == QJsonParseError::NoError && doc.isObject()) ? doc.object() : QJsonObject{};
    const bool havePub = unB64(obj.value("pubkey").toString(), id.m_pub.data(), id.m_pub.size());
    bool havePriv = false;
    bool migratedFromPlaintext = false;
#if defined(Q_OS_WIN)
    const QString dpapiB64 = obj.value("privkey_dpapi").toString();
    if (!dpapiB64.isEmpty()) {
      const QByteArray raw = unprotectWithDpapi(QByteArray::fromBase64(dpapiB64.toUtf8()));
      if (raw.size() == 32) {
        memcpy(id.m_priv.data(), raw.constData(), 32);
        havePriv = true;
      }
    }
#endif
    if (!havePriv) {
      havePriv = unB64(obj.value("privkey").toString(), id.m_priv.data(), 32);
#if defined(Q_OS_WIN)
      if (havePriv)
        migratedFromPlaintext = true;
#endif
    }
    if (havePub && havePriv) {
      // re-derive priv buffer into the 64-byte layout used at signing time
      memset(id.m_priv.data() + 32, 0, 32);
      id.m_deviceId = obj.value("device_id").toString();
      id.m_name = obj.value("name").toString();
      // integrity check: device_id must match pubkey
      if (id.m_deviceId == deviceIdFromPubkey(id.m_pub.data(), id.m_pub.size())) {
        // Older builds saved the placeholder instead of the computer name, so
        // every paired peer was stored as "this-device".
        bool dirty = migratedFromPlaintext;
        if (isPlaceholderPeerName(id.m_name)) {
          const QString hostName = QSysInfo::machineHostName().trimmed();
          if (!hostName.isEmpty()) {
            id.m_name = hostName;
            dirty = true;
          }
        }
        if (dirty)
          id.save();
        return id;
      }
    }
  }

  // create new identity
  KeyPair kp;
  if (!generateKeyPair(kp))
    return std::nullopt;

  id.m_pub = kp.pub;
  memset(id.m_priv.data(), 0, id.m_priv.size());
  memcpy(id.m_priv.data(), kp.priv.data(), 32);
  id.m_deviceId = deviceIdFromPubkey(id.m_pub.data(), id.m_pub.size());

  if (isPlaceholderPeerName(id.m_name)) {
    const QString hostName = QSysInfo::machineHostName().trimmed();
    if (!hostName.isEmpty())
      id.m_name = hostName;
  }

  // persist (DPAPI-protected on Windows when available)
  if (!id.save())
    return std::nullopt;
  return id;
}

const std::array<uint8_t, 32> &DeviceIdentity::publicKey() const
{
  return m_pub;
}

QString DeviceIdentity::deviceId() const
{
  return m_deviceId;
}

QString DeviceIdentity::fingerprint() const
{
  return fingerprintFromPubkey(m_pub.data(), m_pub.size());
}

QString DeviceIdentity::name() const
{
  return m_name;
}

void DeviceIdentity::setName(const QString &name)
{
  m_name = name;
}

bool DeviceIdentity::save() const
{
  const QString path = m_storagePath.isEmpty() ? QString::fromUtf8(signKeypath()) : m_storagePath;
  QJsonObject obj;
  obj.insert("pubkey", QString::fromLatin1(b64(m_pub.data(), m_pub.size())));
  bool storedPriv = false;
#if defined(Q_OS_WIN)
  const QByteArray rawSeed(reinterpret_cast<const char *>(m_priv.data()), 32);
  const QByteArray protectedSeed = protectWithDpapi(rawSeed);
  if (!protectedSeed.isEmpty()) {
    obj.insert("privkey_dpapi", QString::fromLatin1(protectedSeed.toBase64()));
    storedPriv = true;
  }
#endif
  if (!storedPriv)
    obj.insert("privkey", QString::fromLatin1(b64(m_priv.data(), 32)));
  obj.insert("device_id", m_deviceId);
  obj.insert("name", m_name);

  QDir().mkpath(QFileInfo(path).absolutePath());
  QSaveFile saveFile(path);
  if (!saveFile.open(QIODevice::WriteOnly | QIODevice::Truncate))
    return false;
  const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
  if (saveFile.write(bytes) != bytes.size()) {
    saveFile.cancelWriting();
    return false;
  }
  return saveFile.commit();
}

QByteArray DeviceIdentity::sign(const QByteArray &message) const
{
  EVP_PKEY *pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, m_priv.data(), 32);
  if (!pkey)
    return {};
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (!ctx) {
    EVP_PKEY_free(pkey);
    return {};
  }
  QByteArray sig(64, Qt::Uninitialized);
  size_t sigLen = size_t(sig.size());
  const bool ok =
      EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, pkey) == 1 &&
      EVP_DigestSign(
          ctx, reinterpret_cast<uint8_t *>(sig.data()), &sigLen,
          reinterpret_cast<const uint8_t *>(message.constData()), size_t(message.size())
      ) == 1 &&
      sigLen == 64;
  EVP_MD_CTX_free(ctx);
  EVP_PKEY_free(pkey);
  return ok ? sig : QByteArray{};
}

bool DeviceIdentity::verifySignature(
    const QByteArray &publicKey, const QByteArray &message, const QByteArray &signature
)
{
  if (publicKey.size() != 32 || signature.size() != 64)
    return false;
  EVP_PKEY *pkey = EVP_PKEY_new_raw_public_key(
      EVP_PKEY_ED25519, nullptr, reinterpret_cast<const uint8_t *>(publicKey.constData()), size_t(publicKey.size())
  );
  if (!pkey)
    return false;
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (!ctx) {
    EVP_PKEY_free(pkey);
    return false;
  }
  const bool ok =
      EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, pkey) == 1 &&
      EVP_DigestVerify(
          ctx, reinterpret_cast<const uint8_t *>(signature.constData()), size_t(signature.size()),
          reinterpret_cast<const uint8_t *>(message.constData()), size_t(message.size())
      ) == 1;
  EVP_MD_CTX_free(ctx);
  EVP_PKEY_free(pkey);
  return ok;
}

} // namespace litekvm
