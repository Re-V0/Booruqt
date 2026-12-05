// Copyright (c) 2026 re-v0
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>

// The interface languages: code (the translations/blairqt_<code>.qm name,
// "pl" being the source language with no file) and the name shown in the
// language menu, in that language.
inline QList<QPair<QString, QString>> interfaceLanguages()
{
    return {
        {QStringLiteral("pl"), QStringLiteral("Polski")},
        {QStringLiteral("en"), QStringLiteral("English")},
        {QStringLiteral("de"), QStringLiteral("Deutsch")},
        {QStringLiteral("da"), QStringLiteral("Dansk")},
        {QStringLiteral("ru"), QStringLiteral("Русский")},
        {QStringLiteral("zh_CN"), QStringLiteral("简体中文")},
        {QStringLiteral("ja"), QStringLiteral("日本語")},
    };
}

// The interface language for the system's preferred languages, in the order
// QLocale::uiLanguages() gives them ("zh-Hans-CN", "ja-JP", "de"...);
// English when none of them is translated.
inline QString languageForUiLanguages(const QStringList &uiLanguages)
{
    for (const QString &name : uiLanguages) {
        const QStringList parts = QString(name).replace(QLatin1Char('_'), QLatin1Char('-')).split(QLatin1Char('-'));
        const QString code = parts.value(0).toLower();
        if (code == QStringLiteral("zh")) {
            // Only Simplified Chinese is translated. Traditional (Taiwan,
            // Hong Kong, Macau) readers get the next language they listed.
            const bool traditional = parts.contains(QStringLiteral("Hant"), Qt::CaseInsensitive)
                || parts.contains(QStringLiteral("TW"), Qt::CaseInsensitive)
                || parts.contains(QStringLiteral("HK"), Qt::CaseInsensitive)
                || parts.contains(QStringLiteral("MO"), Qt::CaseInsensitive);
            if (!traditional)
                return QStringLiteral("zh_CN");
            continue;
        }
        for (const auto &language : interfaceLanguages()) {
            if (language.first == code)
                return code;
        }
    }
    return QStringLiteral("en");
}
