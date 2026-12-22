#pragma once
// Shows a source's live picture, letterboxed. The frames come from the Backend as they arrive from the recorder.
#include <QQuickPaintedItem>

class PreviewItem : public QQuickPaintedItem {
    Q_OBJECT
    Q_PROPERTY(QString sourceKey READ sourceKey WRITE setSourceKey NOTIFY sourceKeyChanged)
    Q_PROPERTY(bool hasPicture READ hasPicture NOTIFY hasPictureChanged)

public:
    explicit PreviewItem(QQuickItem *parent = nullptr);
    QString sourceKey() const { return m_key; }
    void setSourceKey(const QString &key);
    bool hasPicture() const { return m_hasPicture; }
    void paint(QPainter *painter) override;

signals:
    void sourceKeyChanged();
    void hasPictureChanged();

private:
    QString m_key;
    bool m_hasPicture = false;
};
