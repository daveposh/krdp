// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "InputHandler.h"

#include <atomic>

#include <QKeyEvent>
#include <QMetaObject>
#include <QSet>

#include <optional>

#include <xkbcommon/xkbcommon.h>

#include "PeerContext_p.h"

#include "krdp_logging.h"

namespace KRdp
{

class KRDP_NO_EXPORT InputHandler::Private
{
public:
    RdpConnection *session;
    rdpInput *input;
    std::optional<QPointF> lastMousePosition;
    // Keycodes the client currently holds, so they can be released if a key-release
    // is lost and the client re-synchronizes its keyboard state.
    QSet<quint32> pressedKeys;

    // Coalesce high-rate (120-240 Hz) pointer motion packets asynchronously so the
    // FreeRDP session thread never stalls on Qt::BlockingQueuedConnection.
    std::atomic<uint32_t> pendingMovePacked{0};
    std::atomic_bool movePending{false};

    void flushCoalescedMove(InputHandler *inputHandler)
    {
        if (movePending.exchange(false, std::memory_order_acq_rel)) {
            const uint32_t packed = pendingMovePacked.load(std::memory_order_acquire);
            const uint16_t mx = static_cast<uint16_t>(packed >> 16);
            const uint16_t my = static_cast<uint16_t>(packed & 0xFFFFu);
            inputHandler->mouseEvent(mx, my, PTR_FLAGS_MOVE);
        }
    }
};

BOOL inputSynchronizeEvent(rdpInput *input, uint32_t flags)
{
    auto *handler = reinterpret_cast<PeerContext *>(input->context)->inputHandler;
    QMetaObject::invokeMethod(
        handler,
        [handler, flags]() {
            handler->synchronizeEvent(flags);
        },
        Qt::QueuedConnection);
    return TRUE;
}

BOOL inputMouseEvent(rdpInput *input, uint16_t flags, uint16_t x, uint16_t y)
{
    auto *handler = reinterpret_cast<PeerContext *>(input->context)->inputHandler;
    if (flags == PTR_FLAGS_MOVE) {
        handler->d->pendingMovePacked.store((static_cast<uint32_t>(x) << 16) | static_cast<uint32_t>(y), std::memory_order_release);
        if (!handler->d->movePending.exchange(true, std::memory_order_acq_rel)) {
            QMetaObject::invokeMethod(
                handler,
                [handler]() {
                    handler->d->flushCoalescedMove(handler);
                },
                Qt::QueuedConnection);
        }
        return TRUE;
    }

    QMetaObject::invokeMethod(
        handler,
        [handler, x, y, flags]() {
            handler->d->flushCoalescedMove(handler);
            handler->mouseEvent(x, y, flags);
        },
        Qt::QueuedConnection);
    return TRUE;
}

BOOL inputExtendedMouseEvent(rdpInput *input, uint16_t flags, uint16_t x, uint16_t y)
{
    if (!(flags & (PTR_FLAGS_MOVE | PTR_XFLAGS_BUTTON1 | PTR_XFLAGS_BUTTON2))) {
        return FALSE;
    }
    if (flags & PTR_FLAGS_MOVE) {
        return inputMouseEvent(input, PTR_FLAGS_MOVE, x, y);
    }
    auto *handler = reinterpret_cast<PeerContext *>(input->context)->inputHandler;
    QMetaObject::invokeMethod(
        handler,
        [handler, x, y, flags]() {
            handler->d->flushCoalescedMove(handler);
            handler->extendedMouseEvent(x, y, flags);
        },
        Qt::QueuedConnection);
    return TRUE;
}

BOOL inputKeyboardEvent(rdpInput *input, uint16_t flags, uint8_t code)
{
    auto *handler = reinterpret_cast<PeerContext *>(input->context)->inputHandler;
    QMetaObject::invokeMethod(
        handler,
        [handler, code, flags]() {
            handler->d->flushCoalescedMove(handler);
            handler->keyboardEvent(uint16_t(code), flags);
        },
        Qt::QueuedConnection);
    return TRUE;
}

BOOL inputUnicodeKeyboardEvent(rdpInput *input, uint16_t flags, uint16_t code)
{
    auto *handler = reinterpret_cast<PeerContext *>(input->context)->inputHandler;
    QMetaObject::invokeMethod(
        handler,
        [handler, code, flags]() {
            handler->d->flushCoalescedMove(handler);
            handler->unicodeKeyboardEvent(code, flags);
        },
        Qt::QueuedConnection);
    return TRUE;
}

InputHandler::InputHandler(KRdp::RdpConnection *session)
    : QObject(nullptr)
    , d(std::make_unique<Private>())
{
    d->session = session;
}

InputHandler::~InputHandler() noexcept
{
}

void InputHandler::initialize(rdpInput *input)
{
    d->input = input;
    input->SynchronizeEvent = inputSynchronizeEvent;
    input->MouseEvent = inputMouseEvent;
    input->ExtendedMouseEvent = inputExtendedMouseEvent;
    input->KeyboardEvent = inputKeyboardEvent;
    input->UnicodeKeyboardEvent = inputUnicodeKeyboardEvent;
}

bool InputHandler::synchronizeEvent(uint32_t /*flags*/)
{
    // Client is resynchronizing its keyboard state; release any keys we still
    // believe are held so a lost key-release does not leave a key stuck down.
    const auto stuck = d->pressedKeys;
    d->pressedKeys.clear();
    if (!stuck.isEmpty()) {
        qCDebug(KRDP) << "Keyboard synchronize: releasing" << stuck.size() << "held key(s)";
    }
    for (auto keycode : stuck) {
        auto event = std::make_shared<QKeyEvent>(QEvent::KeyRelease, 0, Qt::KeyboardModifiers{}, keycode, 0, 0);
        Q_EMIT inputEvent(event);
    }
    return true;
}

bool InputHandler::mouseEvent(uint16_t x, uint16_t y, uint16_t flags)
{
    QPointF position = QPointF(x, y);

    // A client may send a move to where its pointer already is: Microsoft's
    // client for macOS does when the cursor's shape changes. That says nothing
    // new, but passed on it would put the cursor back there after something
    // else moved it, another client or the session's own mouse.
    if (flags == PTR_FLAGS_MOVE && position == d->lastMousePosition) {
        return true;
    }

    // Track last known mouse position for wheel events from clients
    // that send (0,0) as the position (e.g. Microsoft Remote Desktop)
    if (flags & PTR_FLAGS_MOVE) {
        d->lastMousePosition = position;
    }

    Qt::MouseButton button = Qt::NoButton;
    if (flags & PTR_FLAGS_BUTTON1) {
        button = Qt::LeftButton;
    } else if (flags & PTR_FLAGS_BUTTON2) {
        button = Qt::RightButton;
    } else if (flags & PTR_FLAGS_BUTTON3) {
        button = Qt::MiddleButton;
    }

    if (flags & PTR_FLAGS_WHEEL || flags & PTR_FLAGS_HWHEEL) {
        // Use last known mouse position if the client sends (0,0)
        if (position.isNull() && d->lastMousePosition) {
            position = *d->lastMousePosition;
        }
        auto axis = flags & WheelRotationMask;
        if (axis & PTR_FLAGS_WHEEL_NEGATIVE) {
            axis = (~axis & WheelRotationMask) + 1;
        }
        axis *= flags & PTR_FLAGS_WHEEL_NEGATIVE ? 1 : -1;
        // The RDP protocol uses 120 units per standard wheel notch
        // (15 degrees of rotation). Dividing by 8 converts to degrees,
        // which we store in pixelDelta as a continuous scroll value.
        auto degrees = axis / 8.0;
        if (flags & PTR_FLAGS_WHEEL) {
            auto event = std::make_shared<QWheelEvent>(position,
                                                       QPointF{},
                                                       QPoint{0, qRound(degrees)},
                                                       QPoint{0, axis},
                                                       Qt::NoButton,
                                                       Qt::KeyboardModifiers{},
                                                       Qt::NoScrollPhase,
                                                       false);
            Q_EMIT inputEvent(event);
        }
        if (flags & PTR_FLAGS_HWHEEL) {
            auto event = std::make_shared<QWheelEvent>(position,
                                                       QPointF{},
                                                       QPoint{qRound(-degrees), 0},
                                                       QPoint{-axis, 0},
                                                       Qt::NoButton,
                                                       Qt::KeyboardModifiers{},
                                                       Qt::NoScrollPhase,
                                                       false);
            Q_EMIT inputEvent(event);
        }
        return true;
    }

    if (button != Qt::NoButton) {
        sendMouseButtonEvent(position, button, flags & PTR_FLAGS_DOWN);
    } else if (flags & PTR_FLAGS_MOVE) {
        Q_EMIT inputEvent(std::make_shared<QMouseEvent>(QEvent::MouseMove, position, QPointF{}, Qt::NoButton, Qt::NoButton, Qt::NoModifier));
    }

    return true;
}

bool InputHandler::extendedMouseEvent(uint16_t x, uint16_t y, uint16_t flags)
{
    if (flags & PTR_FLAGS_MOVE) {
        return mouseEvent(x, y, PTR_FLAGS_MOVE);
    }

    Qt::MouseButton button = Qt::NoButton;
    if (flags & PTR_XFLAGS_BUTTON1) {
        button = Qt::BackButton;
    } else if (flags & PTR_XFLAGS_BUTTON2) {
        button = Qt::ForwardButton;
    } else {
        return false;
    }

    sendMouseButtonEvent(QPointF(x, y), button, flags & PTR_XFLAGS_DOWN);
    return true;
}

void InputHandler::sendMouseButtonEvent(const QPointF &position, Qt::MouseButton button, bool pressed)
{
    d->lastMousePosition = position;
    const auto type = pressed ? QEvent::MouseButtonPress : QEvent::MouseButtonRelease;
    Q_EMIT inputEvent(std::make_shared<QMouseEvent>(type, position, QPointF{}, button, button, Qt::NoModifier));
}

bool InputHandler::keyboardEvent(uint16_t code, uint16_t flags)
{
    auto virtualCode = GetVirtualKeyCodeFromVirtualScanCode(flags & KBD_FLAGS_EXTENDED ? code | KBDEXT : code, 4);
    virtualCode = flags & KBD_FLAGS_EXTENDED ? virtualCode | KBDEXT : virtualCode;

    quint32 keycode = GetKeycodeFromVirtualKeyCode(virtualCode, WINPR_KEYCODE_TYPE_EVDEV);

    auto type = flags & KBD_FLAGS_RELEASE ? QEvent::KeyRelease : QEvent::KeyPress;

    if (type == QEvent::KeyRelease) {
        d->pressedKeys.remove(keycode);
    } else {
        d->pressedKeys.insert(keycode);
    }

    auto event = std::make_shared<QKeyEvent>(type, 0, Qt::KeyboardModifiers{}, keycode, 0, 0);
    Q_EMIT inputEvent(event);

    return true;
}

bool InputHandler::unicodeKeyboardEvent(uint16_t code, uint16_t flags)
{
    auto text = QString(QChar::fromUcs2(code));
    auto keysym = xkb_utf32_to_keysym(text.toUcs4().first());
    if (!keysym) {
        return true;
    }

    auto type = flags & KBD_FLAGS_RELEASE ? QEvent::KeyRelease : QEvent::KeyPress;

    auto event = std::make_shared<QKeyEvent>(type, 0, Qt::KeyboardModifiers{}, 0, keysym, 0);
    Q_EMIT inputEvent(event);

    return true;
}

}

#include "moc_InputHandler.cpp"
