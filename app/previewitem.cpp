#include "previewitem.h"

#include "backend.h"

#include <QPainter>

PreviewItem::PreviewItem(QQuickItem *parent) : QQuickPaintedItem(parent)
{
    if (Backend *b = Backend::instance()) {
        connect(b, &Backend::frameChanged, this, [this](const QString &key) {
            if (key != m_key)
                return;
            if (!m_hasPicture) {
                m_hasPicture = true;
                emit hasPictureChanged();
            }
            update();
        });
    }
}

void PreviewItem::setSourceKey(const QString &key)
{
    if (key == m_key)
        return;
    m_key = key;
    m_hasPicture = Backend::instance() && !Backend::instance()->frame(key).isNull();
    emit sourceKeyChanged();
    emit hasPictureChanged();
    update();
}

void PreviewItem::paint(QPainter *painter)
{
    const QImage image = Backend::instance() ? Backend::instance()->frame(m_key) : QImage();
    if (image.isNull())
        return;
    const QSizeF fitted = QSizeF(image.size()).scaled(size(), Qt::KeepAspectRatio);
    const QRectF target((width() - fitted.width()) / 2, (height() - fitted.height()) / 2, fitted.width(), fitted.height());
    painter->setRenderHint(QPainter::SmoothPixmapTransform);
    painter->drawImage(target, image);
}
