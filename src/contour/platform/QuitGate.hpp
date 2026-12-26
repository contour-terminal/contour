// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The door a quit from outside every window comes through: the Dock's Quit, the tray's, a logout. Qt turns
/// each into one QEvent::Quit to the application, which would close every window; the gate can hold it.

#include <QtCore/QObject>

#include <cstdint>
#include <functional>

namespace contour::platform
{

/// Who asked the application to quit.
enum class QuitOrigin : uint8_t
{
    User = 0, ///< The user, through the Dock, the tray, or an application command; or not known.
    System,   ///< The system, to log out, restart or shut down: it must not be kept waiting.
};

/// What becomes of a quit.
enum class QuitVerdict : uint8_t
{
    Proceed = 0, ///< The application quits, closing its windows.
    Hold,        ///< It goes on: a question is up, and its answer may quit again.
};

/// Whether the quit being delivered now is the system's (macOS: the reason in the quit Apple event).
/// @return System for a logout, restart or shutdown; User elsewhere, and on every other platform, where the
///         session manager announces the end of the session instead (QGuiApplication::commitDataRequest).
/// @pre GUI (main) thread, while the quit is delivered.
[[nodiscard]] QuitOrigin currentQuitOrigin();

/// Decides every QEvent::Quit the application receives, for as long as the gate lives.
class QuitGate final: public QObject
{
    Q_OBJECT

  public:
    /// Watches QCoreApplication::instance(), which must exist.
    /// @param origin Tells who asked; currentQuitOrigin() outside tests.
    /// @param decide Says what becomes of it.
    /// @param parent The Qt parent.
    QuitGate(std::function<QuitOrigin()> origin,
             std::function<QuitVerdict(QuitOrigin)> decide,
             QObject* parent = nullptr);

    /// Holds back the application's Quit when the decision says so. @see QObject::eventFilter
    [[nodiscard]] bool eventFilter(QObject* watched, QEvent* event) override;

  private:
    std::function<QuitOrigin()> _origin;
    std::function<QuitVerdict(QuitOrigin)> _decide;
};

} // namespace contour::platform
