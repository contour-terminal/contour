// SPDX-License-Identifier: Apache-2.0
#ifdef __linux__

    #include <contour/Logging.hpp>
    #include <contour/platform/DBusNotificationTransport.hpp>
    #include <contour/platform/DBusSignalSubscription.hpp>
    #include <contour/platform/PortalCall.hpp>

    #include <QtCore/QStringList>
    #include <QtCore/QVariantMap>
    #include <QtDBus/QDBusMessage>
    #include <QtDBus/QDBusPendingCallWatcher>
    #include <QtDBus/QDBusPendingReply>

    #include <algorithm>
    #include <array>
    #include <string>
    #include <utility>

namespace contour::platform
{

namespace
{
    // The one string trio every call and every match rule is addressed with.
    constexpr auto NotificationsSource = DBusSignalSource {
        .service = QLatin1StringView("org.freedesktop.Notifications"),
        .path = QLatin1StringView("/org/freedesktop/Notifications"),
        .interfaceName = QLatin1StringView("org.freedesktop.Notifications"),
    };

    // A function rather than a constant because SLOT() expands to qFlagLocation(), which is neither
    // constexpr nor safe to run before main().
    [[nodiscard]] std::array<DBusSignalSubscription, 2> signalSubscriptions()
    {
        return {
            DBusSignalSubscription { QLatin1StringView("NotificationClosed"),
                                     SLOT(onNotificationClosed(uint, uint)) },
            DBusSignalSubscription { QLatin1StringView("ActionInvoked"),
                                     SLOT(onActionInvoked(uint, QString)) },
        };
    }

    [[nodiscard]] QDBusMessage notificationCall(QLatin1StringView method)
    {
        return QDBusMessage::createMethodCall(
            NotificationsSource.service, NotificationsSource.path, NotificationsSource.interfaceName, method);
    }

    /// A character a markup body must escape, and the entity it becomes.
    struct MarkupEscape
    {
        char16_t character;
        QLatin1StringView entity;
    };

    /// Every character the Desktop Notifications Specification's body markup gives a meaning to.
    constexpr auto MarkupEscapes = std::array {
        MarkupEscape { .character = u'&', .entity = QLatin1StringView("&amp;") },
        MarkupEscape { .character = u'<', .entity = QLatin1StringView("&lt;") },
        MarkupEscape { .character = u'>', .entity = QLatin1StringView("&gt;") },
    };

    /// @return @p text with each character MarkupEscapes names replaced by its entity.
    [[nodiscard]] QString escapedForMarkup(QString const& text)
    {
        auto escaped = QString {};
        escaped.reserve(text.size());
        for (auto const ch: text)
        {
            auto const escape = std::ranges::find(MarkupEscapes, ch.unicode(), &MarkupEscape::character);
            if (escape != MarkupEscapes.end())
                escaped += escape->entity;
            else
                escaped += ch;
        }
        return escaped;
    }

    /// @return @p body as a server reading it as @p format must be handed it to show it as written.
    [[nodiscard]] QString bodyFor(std::string const& body, NotificationBodyFormat format)
    {
        auto text = QString::fromStdString(body);
        switch (format)
        {
            case NotificationBodyFormat::PlainText: return text;
            case NotificationBodyFormat::Markup: return escapedForMarkup(text);
        }
        return text;
    }
} // namespace

DBusNotificationTransport::DBusNotificationTransport(QObject* parent):
    QObject(parent), _bus { QDBusConnection::sessionBus() }
{
    // Asked once and not waited for, as every call here is: a server that never answers leaves the
    // markup assumption standing. Parented to this, so a reply after this is gone reaches nothing.
    auto* const watcher = new QDBusPendingCallWatcher(
        _bus.asyncCall(notificationCall(QLatin1StringView("GetCapabilities")), DBusCallTimeoutMilliseconds),
        this);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](auto* self) {
        auto const reply = QDBusPendingReply<QStringList>(*self);
        self->deleteLater();
        if (reply.isError())
        {
            notifierLog()("Failed to ask the notification server for its capabilities: {}",
                          reply.error().message().toStdString());
            return;
        }
        _bodyFormat = notificationBodyFormatOf(reply.value());
    });
}

NotificationBodyFormat notificationBodyFormatOf(QStringList const& capabilities)
{
    return capabilities.contains(QStringLiteral("body-markup")) ? NotificationBodyFormat::Markup
                                                                : NotificationBodyFormat::PlainText;
}

QVariantList buildFreedesktopNotifyArguments(vtbackend::DesktopNotification const& notification,
                                             NotificationTransport::ServerId replacesId,
                                             NotificationBodyFormat bodyFormat)
{
    auto const appName = notification.applicationName.empty()
                             ? QStringLiteral("contour")
                             : QString::fromStdString(notification.applicationName);

    auto hints = QVariantMap {};
    hints["urgency"] = QVariant::fromValue(toFreedesktopUrgency(notification.urgency));
    // Only a notice that asked to be silent says so; DesktopDefault leaves the server's own policy.
    if (notification.sound == vtbackend::NotificationSound::Silent)
        hints["suppress-sound"] = true;

    // The default action is what a click on the popup triggers.
    auto const actions = QStringList { QStringLiteral("default"), QStringLiteral("Activate") };

    // org.freedesktop.Notifications.Notify, signature susssasa{sv}i:
    // STRING app_name, UINT32 replaces_id, STRING app_icon, STRING summary,
    // STRING body, ARRAY actions, DICT hints, INT32 expire_timeout.
    // The casts are load-bearing: QDBusInterface::call used to deduce the wire types from the C++
    // argument types, and a QVariant built from the wrong integer type marshals as the wrong D-Bus
    // type, which the notification server rejects outright.
    return QVariantList {
        appName,
        QVariant::fromValue(static_cast<quint32>(replacesId)),
        QStringLiteral(""), // app_icon (empty)
        QString::fromStdString(notification.title),
        bodyFor(notification.body, bodyFormat),
        actions,
        hints,
        QVariant::fromValue(static_cast<int>(notification.timeout)),
    };
}

void DBusNotificationTransport::notify(vtbackend::DesktopNotification const& notification,
                                       ServerId replacesId,
                                       SentHandler onSent)
{
    auto message = notificationCall(QLatin1StringView("Notify"));
    message.setArguments(buildFreedesktopNotifyArguments(notification, replacesId, _bodyFormat));

    // Parented to this, so a transport destroyed with a call in flight takes its watcher with it and
    // the handler -- which reaches back into the notifier that owns us -- is simply never run.
    auto* const watcher =
        new QDBusPendingCallWatcher(_bus.asyncCall(message, DBusCallTimeoutMilliseconds), this);

    QObject::connect(
        watcher, &QDBusPendingCallWatcher::finished, this, [onSent = std::move(onSent)](auto* self) {
            auto const reply = QDBusPendingReply<uint>(*self);
            self->deleteLater();

            if (reply.isError())
            {
                notifierLog()("Failed to send notification: {}", reply.error().message().toStdString());
                onSent(std::nullopt);
                return;
            }

            onSent(reply.value());
        });
}

void DBusNotificationTransport::close(ServerId serverId)
{
    auto message = notificationCall(QLatin1StringView("CloseNotification"));
    message.setArguments({ QVariant::fromValue(static_cast<quint32>(serverId)) });

    // Sent and forgotten: there is nothing in the reply the caller acts on, and waiting for it was
    // what made closing a notification able to stall the terminal thread.
    _bus.asyncCall(message, DBusCallTimeoutMilliseconds);
}

void DBusNotificationTransport::subscribe(ClosedHandler onClosed, ActivatedHandler onActivated)
{
    _onClosed = std::move(onClosed);
    _onActivated = std::move(onActivated);

    _subscription = subscribeToDBusSignals(_bus, NotificationsSource, this, signalSubscriptions());
}

void DBusNotificationTransport::onNotificationClosed(uint id, uint reason)
{
    // Observed: the notification daemon is telling us this happened, so the close report Contour
    // sends back over the PTY is a fact rather than an assumption.
    if (_onClosed)
        _onClosed(id, reason, vtbackend::CloseReport::Observed);
}

void DBusNotificationTransport::onActionInvoked(uint id, QString const& actionKey)
{
    (void) actionKey; // We only register the "default" action.

    if (_onActivated)
        _onActivated(id);
}

} // namespace contour::platform

#endif // defined(__linux__)
