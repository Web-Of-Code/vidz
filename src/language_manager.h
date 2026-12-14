#pragma once

#include <QObject>
#include <QString>
#include <QTranslator>
#include <QtQml/qqmlregistration.h>

class QQmlEngine;

// Holds the interface language (English, French or Spanish), switches it live and remembers it.
class LanguageManager : public QObject {
  Q_OBJECT
  QML_ELEMENT
  QML_UNCREATABLE("Created by the application")
  Q_PROPERTY(QString language READ language NOTIFY languageChanged)

 public:
  explicit LanguageManager(QQmlEngine& engine, QObject* parent = nullptr);

  QString language() const { return language_; }  // en, fr or es.

  // Applies a language and saves it. Unknown codes fall back to English.
  Q_INVOKABLE void setLanguage(const QString& code) { apply(code, true); }

  // Applies a language without saving it, for the startup default.
  void apply(const QString& code, bool save);

  // The saved choice, else the system language if supported, else English.
  static QString initial_language();

 signals:
  void languageChanged();

 private:
  QQmlEngine& engine_;
  QTranslator translator_;
  QString language_ = QStringLiteral("en");
};
