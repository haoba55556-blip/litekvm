// SPDX-FileCopyrightText: (C) 2026 LiteKVM Devs
// SPDX-License-Identifier: GPL-2.0-only
#include "ElevatedCore.h"

#include "common/Settings.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>

#if defined(Q_OS_WIN)
// shellapi.h uses types from windows.h (HDROP, SHELLEXECUTEINFOW). clang-format
// would sort these includes and put shellapi.h first, which breaks MSVC.
// clang-format off
#include <windows.h>
#include <shellapi.h>
// clang-format on
#endif

namespace litekvm {

namespace {

QString legacyScriptPath()
{
  const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
  return dir + QStringLiteral("/litekvm-core-launch.cmd");
}

bool containsUnsafeBatchChars(const QString &value)
{
  for (const QChar ch : value) {
    const ushort c = ch.unicode();
    if (c < 0x20 || ch == QLatin1Char('%') || ch == QLatin1Char('!') || ch == QLatin1Char('&') ||
        ch == QLatin1Char('|') || ch == QLatin1Char('^') || ch == QLatin1Char('<') || ch == QLatin1Char('>')) {
      return true;
    }
  }
  return false;
}

QString quoteWindowsArg(const QString &arg)
{
  if (!arg.isEmpty() && !arg.contains(QLatin1Char(' ')) && !arg.contains(QLatin1Char('\t')) &&
      !arg.contains(QLatin1Char('"'))) {
    return arg;
  }
  QString out;
  out.append(QLatin1Char('"'));
  int backslashes = 0;
  for (const QChar ch : arg) {
    if (ch == QLatin1Char('\\')) {
      ++backslashes;
    } else if (ch == QLatin1Char('"')) {
      out.append(QString(backslashes * 2 + 1, QLatin1Char('\\')));
      out.append(QLatin1Char('"'));
      backslashes = 0;
    } else {
      out.append(QString(backslashes, QLatin1Char('\\')));
      backslashes = 0;
      out.append(ch);
    }
  }
  out.append(QString(backslashes * 2, QLatin1Char('\\')));
  out.append(QLatin1Char('"'));
  return out;
}

int runSchtasks(const QStringList &args, QString *error)
{
  QProcess process;
  process.start(QStringLiteral("schtasks"), args);
  if (!process.waitForStarted(5000)) {
    if (error)
      *error = QStringLiteral("schtasks did not start");
    return -1;
  }
  process.waitForFinished(20000);
  if (error)
    *error = QString::fromLocal8Bit(process.readAllStandardError());
  return process.exitCode();
}

#if defined(Q_OS_WIN)
bool runElevatedDirect(const QString &exe, const QStringList &args, QString *error)
{
  QStringList quoted;
  quoted.reserve(args.size());
  for (const QString &arg : args)
    quoted.append(quoteWindowsArg(arg));

  const std::wstring fileW = QDir::toNativeSeparators(exe).toStdWString();
  const std::wstring paramsW = quoted.join(QLatin1Char(' ')).toStdWString();
  const std::wstring dirW = QDir::toNativeSeparators(QFileInfo(exe).absolutePath()).toStdWString();

  SHELLEXECUTEINFOW info{};
  info.cbSize = sizeof(info);
  info.fMask = SEE_MASK_NOASYNC;
  info.lpVerb = L"runas";
  info.lpFile = fileW.c_str();
  info.lpParameters = paramsW.c_str();
  info.lpDirectory = dirW.c_str();
  info.nShow = SW_HIDE;
  if (!ShellExecuteExW(&info)) {
    if (error)
      *error = QStringLiteral("UAC consent was not granted (error %1)").arg(GetLastError());
    return false;
  }
  return true;
}
#endif

} // namespace

bool ElevatedCore::supported()
{
#if defined(Q_OS_WIN)
  return true;
#else
  return false;
#endif
}

bool ElevatedCore::isEnabled()
{
  return Settings::value(QStringLiteral("litekvm/elevateCore")).toBool();
}

void ElevatedCore::setEnabled(bool enabled)
{
  Settings::setValue(QStringLiteral("litekvm/elevateCore"), enabled);
  if (!enabled && supported()) {
    QFile::remove(legacyScriptPath());
    runSchtasks(deleteTaskArguments(QLatin1String(kTaskName)), nullptr);
  }
}

QString ElevatedCore::launcherScript(const QString &exe, const QStringList &args)
{
  if (exe.isEmpty() || containsUnsafeBatchChars(exe) || exe.contains(QLatin1Char('"')))
    return {};
  QString body = QStringLiteral("@echo off\r\n\"%1\"").arg(exe);
  for (const QString &arg : args) {
    if (containsUnsafeBatchChars(arg))
      return {};
    body += QLatin1Char(' ');
    body += quoteWindowsArg(arg);
  }
  body += QStringLiteral("\r\n");
  return body;
}

QStringList ElevatedCore::createTaskArguments(const QString &taskName, const QString &scriptPath)
{
  // /IT: only while the user is logged on, so the core shares the interactive
  // desktop. /RL HIGHEST: elevated. The secure desktop is still out of reach.
  const QString action = QStringLiteral("cmd.exe /c \"%1\"").arg(scriptPath);
  return {
      QStringLiteral("/Create"),
      QStringLiteral("/F"),
      QStringLiteral("/TN"),
      taskName,
      QStringLiteral("/SC"),
      QStringLiteral("ONCE"),
      QStringLiteral("/ST"),
      QStringLiteral("00:00"),
      QStringLiteral("/RL"),
      QStringLiteral("HIGHEST"),
      QStringLiteral("/IT"),
      QStringLiteral("/TR"),
      action
  };
}

QStringList ElevatedCore::runTaskArguments(const QString &taskName)
{
  return {QStringLiteral("/Run"), QStringLiteral("/TN"), taskName};
}

QStringList ElevatedCore::endTaskArguments(const QString &taskName)
{
  return {QStringLiteral("/End"), QStringLiteral("/TN"), taskName};
}

QStringList ElevatedCore::deleteTaskArguments(const QString &taskName)
{
  return {QStringLiteral("/Delete"), QStringLiteral("/F"), QStringLiteral("/TN"), taskName};
}

bool ElevatedCore::launch(const QString &exe, const QStringList &args, QString *error)
{
  if (!supported()) {
    if (error)
      *error = QStringLiteral("elevated core launch is only available on Windows");
    return false;
  }

  const QFileInfo exeInfo(exe);
  if (exe.isEmpty() || !exeInfo.exists() || !exeInfo.isFile()) {
    if (error)
      *error = QStringLiteral("core executable not found: %1").arg(exe);
    return false;
  }

  // Never execute a /RL HIGHEST scheduled task pointing at a user-writable
  // script in %APPDATA% (local privilege escalation / UAC bypass). Clean up any
  // legacy script left by older builds and launch the executable directly via
  // UAC consent instead (or use daemon/service mode for unattended elevation).
  QFile::remove(legacyScriptPath());

#if defined(Q_OS_WIN)
  return runElevatedDirect(exeInfo.absoluteFilePath(), args, error);
#else
  (void)args;
  if (error)
    *error = QStringLiteral("elevated core launch is only available on Windows");
  return false;
#endif
}

bool ElevatedCore::endRunningTask()
{
  if (!supported())
    return false;
  return runSchtasks(endTaskArguments(QLatin1String(kTaskName)), nullptr) == 0;
}

} // namespace litekvm
