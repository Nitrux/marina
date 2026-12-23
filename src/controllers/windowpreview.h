// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <QQuickImageProvider>

namespace Marina
{
class WindowPreviewProvider final : public QQuickImageProvider
{
public:
    WindowPreviewProvider();
    QImage requestImage(const QString &id, QSize *size, const QSize &requestedSize) override;
};
}
