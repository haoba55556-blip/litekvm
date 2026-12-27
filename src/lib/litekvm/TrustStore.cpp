// SPDX-FileCopyrightText: (C) 2026 LiteKVM Devs
// SPDX-License-Identifier: GPL-2.0-only
// LiteKVM trust store — persisted list of paired devices.
//
// Spec: docs/discovery-pairing-spec.md §6 (litekvm-design repo)
#include "TrustStore.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QMutexLocker>
#include <QSaveFile>

namespace litekvm {

namespace {

QString defaultPath()
{
#if defined(Q_OS_WIN)
  const QString base = qEnvironmentVariable("APPDATA");
#else
  const QString base = qEnvironmentVariable("XDG_CONFIG_HOME", QDir::homePath() + "/.config");
#endif
  return QString("%1/LiteKVM/trust.json").arg(base);
}

QJsonObject entryToJson(const TrustEntry &e)
{
  QJsonObject o;
  o.insert("device_id", e.deviceId);
  o.insert("pubkey", QString::fromLatin1(e.pubkey.toBase64()));
  o.insert("name", e.name);
  o.insert("platform", e.platform);
  o.insert("paired_at", e.pairedAt.toString(Qt::ISODate));
  o.insert("last_addr", e.lastAddr);
  o.insert("last_seen", e.lastSeen.toString(Qt::ISODate));
  return o;
}

std::optional<TrustEntry> entryFromJson(const QJsonObject &o)
{
  TrustEntry e;
  e.deviceId = o.value("device_id").toString();
  e.pubkey = QByteArray::fromBase64(o.value("pubkey").toString().toUtf8());
  e.name = o.value("name").toString();
  e.platform = o.value("platform").toString();
  e.pairedAt = QDateTime::fromString(o.value("paired_at").toString(), Qt::ISODate);
  e.lastAddr = o.value("last_addr").toString();
  e.lastSeen = QDateTime::fromString(o.value("last_seen").toString(), Qt::ISODate);
  if (e.deviceId.isEmpty() || e.pubkey.isEmpty())
    return std::nullopt;
  return e;
}

} // namespace

TrustStore::TrustStore(const QString &filePath) : m_path(filePath.isEmpty() ? defaultPath() : filePath)
{
  load();
}

bool TrustStore::load()
{
  QMutexLocker lock(&m_mutex);
  m_entries.clear();
  QFile f(m_path);
  if (!f.exists() || !f.open(QIODevice::ReadOnly))
    return false;

  QJsonParseError err{};
  const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
  if (err.error != QJsonParseError::NoError || !doc.isObject()) {
    qWarning() << "TrustStore: failed to parse" << m_path << err.errorString();
    return false;
  }
  const QJsonArray arr = doc.object().value("devices").toArray();
  for (const auto &v : arr) {
    if (auto e = entryFromJson(v.toObject()))
      m_entries.push_back(*e);
  }
  return true;
}

bool TrustStore::save() const
{
  QMutexLocker lock(&m_mutex);
  return saveUnlocked();
}

bool TrustStore::saveUnlocked() const
{
  QJsonArray arr;
  for (const auto &e : m_entries)
    arr.append(entryToJson(e));

  QJsonObject root;
  root.insert("version", 1);
  root.insert("devices", arr);

  QDir().mkpath(QFileInfo(m_path).absolutePath());
  QSaveFile f(m_path);
  if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
    return false;
  const QByteArray data = QJsonDocument(root).toJson(QJsonDocument::Indented);
  if (f.write(data) != data.size()) {
    f.cancelWriting();
    return false;
  }
  return f.commit();
}

bool TrustStore::contains(const QString &deviceId) const
{
  return find(deviceId).has_value();
}

std::optional<TrustEntry> TrustStore::find(const QString &deviceId) const
{
  QMutexLocker lock(&m_mutex);
  for (const auto &e : m_entries) {
    if (e.deviceId == deviceId)
      return e;
  }
  return std::nullopt;
}

bool TrustStore::updateLastAddr(const QString &deviceId, const QString &addr)
{
  if (deviceId.isEmpty() || addr.isEmpty())
    return false;
  QMutexLocker lock(&m_mutex);
  for (auto &entry : m_entries) {
    if (entry.deviceId != deviceId)
      continue;
    if (entry.lastAddr == addr)
      return false;
    entry.lastAddr = addr;
    entry.lastSeen = QDateTime::currentDateTimeUtc();
    return saveUnlocked();
  }
  return false;
}

void TrustStore::upsert(const TrustEntry &entry)
{
  QMutexLocker lock(&m_mutex);
  for (auto &e : m_entries) {
    if (e.deviceId == entry.deviceId) {
      e = entry;
      if (!saveUnlocked())
        qWarning() << "TrustStore: failed to persist updated entry" << m_path;
      return;
    }
  }
  m_entries.push_back(entry);
  if (!saveUnlocked())
    qWarning() << "TrustStore: failed to persist new entry" << m_path;
}

bool TrustStore::remove(const QString &deviceId)
{
  QMutexLocker lock(&m_mutex);
  const auto before = m_entries.size();
  m_entries.erase(
      std::remove_if(m_entries.begin(), m_entries.end(), [&](const TrustEntry &e) { return e.deviceId == deviceId; }),
      m_entries.end()
  );
  if (m_entries.size() != before) {
    if (!saveUnlocked())
      qWarning() << "TrustStore: failed to persist removal" << m_path;
    return true;
  }
  return false;
}

std::vector<TrustEntry> TrustStore::entries() const
{
  QMutexLocker lock(&m_mutex);
  return m_entries;
}

} // namespace litekvm
