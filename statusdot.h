// Shared painter for sidebar and per-tab status indicators.
#pragma once

#include <QColor>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QRadialGradient>
#include <QRectF>
#include <QScreen>
#include <QString>
#include <QWidget>

namespace PengyStatusDot {
inline QColor blendWithWhite(const QColor& c, double amount) {
    auto mix = [&](int channel) { return qRound(channel + (255 - channel) * amount); };
    return QColor(mix(c.red()), mix(c.green()), mix(c.blue()), c.alpha());
}
inline QColor blendWithBlack(const QColor& c, double amount) {
    auto mix = [&](int channel) { return qRound(channel * (1.0 - amount)); };
    return QColor(mix(c.red()), mix(c.green()), mix(c.blue()), c.alpha());
}
inline QColor boostSaturation(const QColor& c, double factor) {
    int h = 0, s = 0, v = 0, a = 0;
    c.getHsv(&h, &s, &v, &a);
    return QColor::fromHsv(h, qMin(255, qRound(s * factor)), v, a);
}
inline QColor gateAndBoost(const QColor& base, double boost) {
    const int mx = qMax(qMax(base.red(), base.green()), base.blue());
    const int mn = qMin(qMin(base.red(), base.green()), base.blue());
    return mx - mn <= 40 ? base : boostSaturation(base, boost);
}
inline QColor withAlpha(const QColor& c, int alpha) {
    QColor out = c; out.setAlpha(alpha); return out;
}
inline void paintGelBead(QPainter* painter, int big, const QColor& base, const QString& mode) {
    const bool dark = mode != QLatin1String("light");
    const QColor tint = gateAndBoost(base, dark ? 1.6 : 1.3);
    const qreal m = big * 0.02;
    const QRectF bead(m, m, big - 2*m, big - 2*m);
    QLinearGradient grad(0, bead.top(), 0, bead.bottom());
    grad.setColorAt(0.0, withAlpha(blendWithWhite(tint, dark ? 0.30 : 0.18), dark ? 238 : 226));
    grad.setColorAt(0.55, withAlpha(tint, dark ? 238 : 226));
    grad.setColorAt(1.0, withAlpha(blendWithBlack(tint, dark ? 0.22 : 0.15), dark ? 238 : 226));
    painter->setBrush(grad); painter->setPen(Qt::NoPen); painter->drawEllipse(bead);
    painter->setClipping(true);
    QPainterPath path; path.addEllipse(bead); painter->setClipPath(path);
    QRadialGradient glint(big*0.38, big*0.24, big*0.30);
    glint.setColorAt(0.0, withAlpha(QColor(255,255,255), dark ? 130 : 160));
    glint.setColorAt(1.0, QColor(255,255,255,0));
    painter->setBrush(glint); painter->drawRect(QRectF(0,0,big,big));
    QRadialGradient bounce(big*0.5, big*0.84, big*0.32);
    bounce.setColorAt(0.0, withAlpha(QColor(255,255,255), dark ? 26 : 36));
    bounce.setColorAt(1.0, QColor(255,255,255,0));
    painter->setBrush(bounce); painter->drawRect(QRectF(0,0,big,big));
}
inline QPixmap render(int diameter, qreal dpr, const QColor& color,
                      const QString& style, const QString& mode) {
    const int px = qMax(1, qRound(diameter * dpr));
    QPixmap pm(px, px); pm.setDevicePixelRatio(dpr); pm.fill(Qt::transparent);
    if (color.isValid() && color.alpha() > 0) {
        const int big = qMax(px, qRound(px * 4.0));
        QImage buffer(big, big, QImage::Format_ARGB32_Premultiplied); buffer.fill(Qt::transparent);
        QPainter painter(&buffer); painter.setRenderHint(QPainter::Antialiasing, true); painter.setPen(Qt::NoPen);
        if (style == QLatin1String("gel")) paintGelBead(&painter, big, color, mode);
        else { painter.setBrush(color); const qreal m=big*0.02; painter.drawEllipse(QRectF(m,m,big-2*m,big-2*m)); }
        painter.end();
        pm = QPixmap::fromImage(buffer.scaled(px, px, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
        pm.setDevicePixelRatio(dpr);
    }
    return pm;
}
inline QIcon fixedIcon(const QPixmap& pixmap) {
    QIcon icon;
    for (QIcon::Mode mode : {QIcon::Normal, QIcon::Disabled, QIcon::Active, QIcon::Selected})
        for (QIcon::State state : {QIcon::Off, QIcon::On}) icon.addPixmap(pixmap, mode, state);
    return icon;
}
inline qreal devicePixelRatioFor(const QWidget* widget) {
    const QScreen* screen = widget ? widget->screen() : nullptr;
    if (!screen) screen = QGuiApplication::primaryScreen();
    return screen ? screen->devicePixelRatio() : 1.0;
}
} // namespace PengyStatusDot
