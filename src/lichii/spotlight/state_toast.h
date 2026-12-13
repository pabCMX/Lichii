// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QWidget>

class QPropertyAnimation;
class QTimer;

namespace Spotlight {

/// Shows the save or load progress and result at the top center of the game window.
/// The game keeps keyboard focus. The status bar shows the full message.
class StateToast final : public QWidget {
    Q_OBJECT

public:
    enum class Tone {
        Working, ///< A save or a load runs
        Done,    ///< It ended well
        Refused, ///< It was refused or failed, or the slot is empty
    };

    explicit StateToast(QWidget* parent);

    /// Shows text over anchor. It fades out after milliseconds, or stays until the next call
    /// when milliseconds is 0. The progress bar goes.
    void ShowText(QWidget* anchor, Tone tone, const QString& text, int milliseconds);

    /// Sets the progress bar to percent (0 to 100). A value below 0 removes the bar.
    void SetProgress(int percent);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent*) override;
    void hideEvent(QHideEvent* event) override;

private:
    void Fit();
    void Position();

    QWidget* anchor = nullptr;
    Tone tone = Tone::Working;
    QString text;
    int progress = -1;
    QTimer* timer;
    QPropertyAnimation* fade;
};

} // namespace Spotlight
