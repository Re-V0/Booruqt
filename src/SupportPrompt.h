// Copyright (c) 2026 re-v0
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <QDateTime>

class QWidget;

// Asking for support (Buy Me a Coffee), now and then. B.LAIR_QT counts its
// starts: the first time after 50, then 40 starts after "Later" and 100
// after "Sure"; after "Never", never. And never twice within 30 days.
// Kept in the settings under support/.
namespace SupportPrompt {

inline constexpr char kUrl[] = "https://buymeacoffee.com/re_v0";

enum class Answer { Sure, Later, Never };

// Counts this start of the program; true when it is time to ask.
bool countStart(const QDateTime &now = QDateTime::currentDateTimeUtc());
void answer(Answer answer, const QDateTime &now = QDateTime::currentDateTimeUtc());
// The question itself; "Sure" opens the page.
Answer ask(QWidget *parent);

} // namespace SupportPrompt
