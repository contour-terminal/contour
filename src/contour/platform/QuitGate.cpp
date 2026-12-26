// SPDX-License-Identifier: Apache-2.0
#include <contour/platform/QuitGate.hpp>

#include <QtCore/QCoreApplication>
#include <QtCore/QEvent>

#include <utility>

namespace contour::platform
{

QuitGate::QuitGate(std::function<QuitOrigin()> origin,
                   std::function<QuitVerdict(QuitOrigin)> decide,
                   QObject* parent):
    QObject { parent }, _origin { std::move(origin) }, _decide { std::move(decide) }
{
    QCoreApplication::instance()->installEventFilter(this);
}

bool QuitGate::eventFilter(QObject* watched, QEvent* event)
{
    if (watched != QCoreApplication::instance() || event->type() != QEvent::Quit)
        return QObject::eventFilter(watched, event);
    if (_decide(_origin()) == QuitVerdict::Proceed)
        return false;
    // Unaccepted, the platform is told that the application does not quit.
    event->ignore();
    return true;
}

#ifndef __APPLE__
QuitOrigin currentQuitOrigin()
{
    return QuitOrigin::User;
}
#endif

} // namespace contour::platform
