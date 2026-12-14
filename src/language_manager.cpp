#include "language_manager.h"

#include <QCoreApplication>
#include <QDir>
#include <QLocale>
#include <QQmlEngine>
#include <QSettings>
#include <QStandardPaths>
#include <QStringList>

namespace {

const QStringList kLanguages = {QStringLiteral("en"), QStringLiteral("fr"), QStringLiteral("es")};

QString settings_path() {
  return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/settings.ini");
}

}  // namespace

LanguageManager::LanguageManager(QQmlEngine& engine, QObject* parent) : QObject(parent), engine_(engine) {}

QString LanguageManager::initial_language() {
  const QSettings settings(settings_path(), QSettings::IniFormat);
  const QString saved = settings.value(QStringLiteral("language")).toString();
  if (kLanguages.contains(saved)) return saved;
  const QString system = QLocale::system().name().left(2);
  return kLanguages.contains(system) ? system : QStringLiteral("en");
}

void LanguageManager::apply(const QString& code, bool save) {
  const QString wanted = kLanguages.contains(code) ? code : QStringLiteral("en");
  QCoreApplication::removeTranslator(&translator_);
  // English is the source text, so it needs no translator.
  if (wanted != QStringLiteral("en") && translator_.load(QStringLiteral(":/i18n/Vidz_%1.qm").arg(wanted))) {
    QCoreApplication::installTranslator(&translator_);
  }
  const bool changed = wanted != language_;
  language_ = wanted;
  engine_.retranslate();
  if (save) {
    QDir().mkpath(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation));
    QSettings settings(settings_path(), QSettings::IniFormat);
    settings.setValue(QStringLiteral("language"), wanted);
  }
  if (changed) emit languageChanged();
}
