// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/state_toast.h"

#include <algorithm>
#include <utility>
#include <QEvent>
#include <QPainter>
#include <QPropertyAnimation>
#include <QTimer>

#include "lichii/spotlight/theme.h"

namespace Spotlight {
namespace {

constexpr auto ToastFlags = Qt::Tool | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint |
                            Qt::WindowTransparentForInput | Qt::WindowDoesNotAcceptFocus;

constexpr int TextHeight = 36;
constexpr int BarHeight = 14;
constexpr int Padding = 14;
constexpr int IconSize = 16;
constexpr int IconGap = 8;
/// The width of the pill while it has a progress bar, so that the bar does not jump.
constexpr int ProgressWidth = 280;

QString PercentText(int percent) {
    return QStringLiteral("%1%").arg(percent);
}

} // namespace

StateToast::StateToast(QWidget* parent)
    : QWidget(parent, ToastFlags), timer(new QTimer(this)),
      fade(new QPropertyAnimation(this, "windowOpacity", this)) {
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    timer->setSingleShot(true);
    fade->setDuration(400);
    fade->setStartValue(1.0);
    fade->setEndValue(0.0);
    fade->setEasingCurve(QEasingCurve::OutCubic);
    connect(timer, &QTimer::timeout, this, [this] { fade->start(); });
    connect(fade, &QPropertyAnimation::finished, this, &QWidget::hide);
}

void StateToast::ShowText(QWidget* widget, Tone tone_, const QString& text_, int milliseconds) {
    if (anchor != widget) {
        if (anchor) {
            anchor->removeEventFilter(this);
        }
        anchor = widget;
        anchor->installEventFilter(this);
    }
    if (parentWidget() != anchor->window()) {
        setParent(anchor->window(), ToastFlags);
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_ShowWithoutActivating);
    }
    tone = tone_;
    text = text_;
    progress = -1;
    Fit();
    fade->stop();
    setWindowOpacity(1);
    show();
    raise();
    update();
    if (milliseconds > 0) {
        timer->start(milliseconds);
    } else {
        timer->stop();
    }
}

void StateToast::SetProgress(int percent) {
    const int value = percent < 0 ? -1 : std::min(percent, 100);
    if (value == progress) {
        return;
    }
    progress = value;
    Fit();
    update();
}

void StateToast::Fit() {
    int width = Padding + IconSize + IconGap + QFontMetrics(Font(13, 600)).horizontalAdvance(text) +
                Padding;
    if (progress >= 0) {
        width += IconGap + QFontMetrics(Font(12)).horizontalAdvance(PercentText(100));
        width = std::max(width, ProgressWidth);
    }
    setFixedSize(width, progress >= 0 ? TextHeight + BarHeight : TextHeight);
    Position();
}

void StateToast::Position() {
    if (!anchor) {
        return;
    }
    move(anchor->mapToGlobal(QPoint{(anchor->width() - width()) / 2, 20}));
}

bool StateToast::eventFilter(QObject* watched, QEvent* event) {
    if (watched == anchor && (event->type() == QEvent::Resize || event->type() == QEvent::Move)) {
        Position();
    }
    return QWidget::eventFilter(watched, event);
}

void StateToast::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Color::Hud());
    painter.drawRoundedRect(rect(), Radius::Inset, Radius::Inset);

    const auto [icon, color] = [this]() -> std::pair<QStringView, QColor> {
        switch (tone) {
        case Tone::Done:
            return {u"check-circle", Color::Success()};
        case Tone::Refused:
            return {u"warning-circle", Color::Warning()};
        case Tone::Working:
            break;
        }
        return {u"circle-notch", Color::Text()};
    }();
    painter.drawPixmap(Padding, (TextHeight - IconSize) / 2,
                       IconPixmap(icon, IconSize, color, devicePixelRatioF()));

    const int text_left = Padding + IconSize + IconGap;
    painter.setFont(Font(13, 600));
    painter.setPen(Color::Text());
    painter.drawText(QRect{text_left, 0, width() - text_left - Padding, TextHeight},
                     Qt::AlignVCenter, text);
    if (progress < 0) {
        return;
    }

    painter.setFont(Font(12));
    painter.setPen(Color::TextSecondary());
    painter.drawText(QRect{text_left, 0, width() - text_left - Padding, TextHeight},
                     Qt::AlignVCenter | Qt::AlignRight, PercentText(progress));
    const QRectF track{qreal(Padding), qreal(TextHeight), qreal(width() - 2 * Padding),
                       qreal(2 * Radius::Track)};
    painter.setPen(Qt::NoPen);
    painter.setBrush(Color::Fill());
    painter.drawRoundedRect(track, Radius::Track, Radius::Track);
    if (progress > 0) {
        QRectF done = track;
        done.setWidth(track.width() * progress / 100.0);
        painter.setBrush(Color::Accent());
        painter.drawRoundedRect(done, Radius::Track, Radius::Track);
    }
}

void StateToast::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    timer->stop();
    fade->stop();
}

} // namespace Spotlight
