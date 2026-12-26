// SPDX-License-Identifier: Apache-2.0
#include <contour/platform/QuitGate.hpp>

#include <QtCore/QCoreApplication>
#include <QtCore/QEvent>
#include <QtCore/QObject>

#include <catch2/catch_test_macros.hpp>

#include <vector>

using contour::platform::QuitGate;
using contour::platform::QuitOrigin;
using contour::platform::QuitVerdict;

TEST_CASE("QuitGate.holds a quit the decision holds, and tells it who asked", "[contour][platform][quit]")
{
    auto origins = std::vector<QuitOrigin> {};
    auto origin = QuitOrigin::User;
    auto gate = QuitGate { [&origin] { return origin; },
                           [&origins](QuitOrigin asked) {
                               origins.push_back(asked);
                               return asked == QuitOrigin::System ? QuitVerdict::Proceed : QuitVerdict::Hold;
                           } };
    auto* const application = QCoreApplication::instance();

    // Offered to the filter directly: a Quit the application itself received would end the test's event loop.
    auto held = QEvent { QEvent::Quit };
    CHECK(gate.eventFilter(application, &held));
    CHECK_FALSE(held.isAccepted());

    origin = QuitOrigin::System;
    auto taken = QEvent { QEvent::Quit };
    CHECK_FALSE(gate.eventFilter(application, &taken));
    CHECK(taken.isAccepted());
    CHECK(origins == std::vector { QuitOrigin::User, QuitOrigin::System });

    // Nothing else is its business.
    auto other = QObject {};
    auto elsewhere = QEvent { QEvent::Quit };
    CHECK_FALSE(gate.eventFilter(&other, &elsewhere));
    auto unrelated = QEvent { QEvent::LanguageChange };
    CHECK_FALSE(gate.eventFilter(application, &unrelated));
    CHECK(origins.size() == 2);
}

TEST_CASE("QuitGate.a held quit reaches no further than the gate", "[contour][platform][quit]")
{
    auto const gate =
        QuitGate { [] { return QuitOrigin::User; }, [](QuitOrigin) { return QuitVerdict::Hold; } };
    auto event = QEvent { QEvent::Quit };
    QCoreApplication::sendEvent(QCoreApplication::instance(), &event);
    CHECK_FALSE(event.isAccepted());
}
