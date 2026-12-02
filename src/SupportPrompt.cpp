// Copyright (c) 2026 re-v0
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "SupportPrompt.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QUrl>
#include <QWidget>

namespace SupportPrompt {

namespace {

const QString kStartsKey = QStringLiteral("support/starts");
const QString kAskAtKey = QStringLiteral("support/askAt");
const QString kAskedAtKey = QStringLiteral("support/askedAt");
const QString kNeverKey = QStringLiteral("support/never");
constexpr int kFirstAsk = 50;
constexpr int kAfterLater = 40;
constexpr int kAfterSure = 100;
constexpr int kDaysBetween = 30;

QString tr(const char *text)
{
    return QCoreApplication::translate("SupportPrompt", text);
}

} // namespace

bool countStart(const QDateTime &now)
{
    QSettings settings;
    const int starts = settings.value(kStartsKey, 0).toInt() + 1;
    settings.setValue(kStartsKey, starts);
    if (settings.value(kNeverKey, false).toBool() || starts < settings.value(kAskAtKey, kFirstAsk).toInt())
        return false;
    const QDateTime asked = settings.value(kAskedAtKey).toDateTime();
    return !asked.isValid() || asked.addDays(kDaysBetween) <= now;
}

void answer(Answer answer, const QDateTime &now)
{
    QSettings settings;
    const int starts = settings.value(kStartsKey, 0).toInt();
    settings.setValue(kAskedAtKey, now);
    switch (answer) {
    case Answer::Sure:
        settings.setValue(kAskAtKey, starts + kAfterSure);
        break;
    case Answer::Later:
        settings.setValue(kAskAtKey, starts + kAfterLater);
        break;
    case Answer::Never:
        settings.setValue(kNeverKey, true);
        break;
    }
}

Answer ask(QWidget *parent)
{
    QMessageBox box(QMessageBox::NoIcon, tr("Wesprzyj B.LAIR_QT"),
                    tr("B.LAIR_QT jest darmowy i powstaje po godzinach. Jeśli ci się podoba, możesz postawić jego autorowi kawę."),
                    QMessageBox::NoButton, parent);
    if (parent)
        box.setIconPixmap(parent->windowIcon().pixmap(64, 64));
    QPushButton *sure = box.addButton(tr("Jasne"), QMessageBox::AcceptRole);
    QPushButton *later = box.addButton(tr("Później"), QMessageBox::RejectRole);
    QPushButton *never = box.addButton(tr("Nigdy"), QMessageBox::DestructiveRole);
    box.setDefaultButton(sure);
    box.setEscapeButton(later);
    box.exec();
    if (box.clickedButton() == sure) {
        QDesktopServices::openUrl(QUrl(QString::fromLatin1(kUrl)));
        return Answer::Sure;
    }
    return box.clickedButton() == never ? Answer::Never : Answer::Later;
}

} // namespace SupportPrompt
