// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <crispy/ThreadSanitizer.hpp>

#include <QtCore/QObject>
#include <QtCore/Qt>

#include <mutex>
#include <type_traits>
#include <utility>

#ifdef CRISPY_THREAD_SANITIZER
    #include <sanitizer/tsan_interface.h>
#endif

namespace contour::platform
{

namespace detail
{
    /// Tells ThreadSanitizer that what this thread wrote so far happens before a later
    /// acquiredAt() of the same @p address on another thread. A no-op without the sanitizer.
    /// @param address The address both sides name.
    inline void releasedAt([[maybe_unused]] void* address) noexcept
    {
#ifdef CRISPY_THREAD_SANITIZER
        __tsan_release(address);
#endif
    }

    /// The receiving half of releasedAt(). A no-op without the sanitizer.
    /// @param address The address both sides name.
    inline void acquiredAt([[maybe_unused]] void* address) noexcept
    {
#ifdef CRISPY_THREAD_SANITIZER
        __tsan_acquire(address);
#endif
    }

    /// A functor on its way through Qt's posted-event queue to another thread.
    ///
    /// The posting thread writes the functor's captures, the receiving thread reads them, and what
    /// orders the two is the mutex of the receiving thread's posted-event list: postEvent() appends
    /// under it, and sendPostedEvents() takes the event out under it before it is delivered. That is a
    /// QMutex inside libQt6Core, which is not instrumented and locks through a futex rather than a
    /// pthread call, so ThreadSanitizer never sees it and would take every capture for a race. This
    /// holder declares that ordering itself: it releases its own address once its captures are written,
    /// and acquires it before they are read or destroyed. Without the sanitizer it is the functor and
    /// nothing more.
    template <typename F>
    class PostedCall
    {
      public:
        explicit PostedCall(F fun): _fun { std::move(fun) } { releasedAt(this); }
        PostedCall(PostedCall&& other) noexcept(std::is_nothrow_move_constructible_v<F>):
            _fun { std::move(other._fun) }
        {
            releasedAt(this);
        }
        PostedCall(PostedCall const&) = delete;
        PostedCall& operator=(PostedCall const&) = delete;
        PostedCall& operator=(PostedCall&&) = delete;
        ~PostedCall() { acquiredAt(this); }

        /// Runs the functor, on the receiving thread.
        void operator()()
        {
            acquiredAt(this);
            _fun();
        }

      private:
        F _fun;
    };
} // namespace detail

/// Posts a functor to be executed on the event loop of the thread that owns @p obj.
///
/// Uses QMetaObject::invokeMethod with Qt::QueuedConnection to ensure the functor
/// is invoked via a QMetaCallEvent, which Qt's event loop processes promptly. Every queued
/// functor in Contour goes through here, so that ThreadSanitizer sees the hand-over.
template <typename F>
void postToObject(QObject* obj, F fun)
{
    QMetaObject::invokeMethod(obj, detail::PostedCall<F> { std::move(fun) }, Qt::QueuedConnection);
}

/// Runs a functor on the thread that owns @p obj and waits for it to return: Qt::BlockingQueuedConnection,
/// in both directions visible to ThreadSanitizer.
///
/// The way there is postToObject()'s. The way back is a QSemaphore inside libQt6Core, released once the
/// functor has run and acquired by this thread's wait -- a futex, which ThreadSanitizer cannot see either, so
/// it would take what the functor wrote and this thread reads afterwards for a race. The functor's last act
/// declares that ordering itself. @p obj must live on another thread, as for Qt::BlockingQueuedConnection.
/// @param obj The object on whose thread @p fun runs.
/// @param fun What to run there. Taken by value; it may capture this thread's locals by reference.
template <typename F>
void invokeBlocking(QObject* obj, F fun)
{
    auto returned = char {}; // Only its address: the token both threads name.
    auto run = [&fun, &returned] {
        fun();
        detail::releasedAt(&returned);
    };
    QMetaObject::invokeMethod(
        obj, detail::PostedCall<decltype(run)> { std::move(run) }, Qt::BlockingQueuedConnection);
    detail::acquiredAt(&returned);
}

/// A QObject that work on another thread may post to for as long as the object lives.
///
/// postToObject() needs the object alive while it posts, which a job that outlives the object cannot know.
/// The job shares this instead: the object's owner withdraws it before the object dies (on the object's
/// thread), a post holds the same mutex, so it either completes before the withdrawal or finds nothing to
/// post to. What was posted before is dropped by Qt with the object.
class PostTarget
{
  public:
    /// @param target The object posts go to. Borrowed until withdraw().
    explicit PostTarget(QObject& target) noexcept: _target { &target } {}

    /// Posts @p fun to the target's thread, unless the target was withdrawn. Callable from any thread.
    /// @param fun What to run there.
    template <typename F>
    void post(F fun)
    {
        auto const lock = std::scoped_lock { _mutex };
        if (_target != nullptr)
            postToObject(_target, std::move(fun));
    }

    /// Drops every later post. Called by the target's owner before the target dies.
    void withdraw() noexcept
    {
        auto const lock = std::scoped_lock { _mutex };
        _target = nullptr;
    }

    /// Whether the target is gone. The answer keeps only on the target's own thread, which is where it is
    /// withdrawn: for a call on its way there by another queue than the target's, asked as it arrives.
    /// @return Whether withdraw() was called.
    [[nodiscard]] bool isWithdrawn() const
    {
        auto const lock = std::scoped_lock { _mutex };
        return _target == nullptr;
    }

  private:
    mutable std::mutex _mutex;
    QObject* _target; ///< Guarded by _mutex; null once withdrawn.
};

} // namespace contour::platform
