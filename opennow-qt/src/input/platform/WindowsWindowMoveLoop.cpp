#include "WindowsWindowMoveLoop.h"

#include <QGuiApplication>
#include <QPlatformSurfaceEvent>

#include <algorithm>
#include <cmath>
#include <utility>

namespace {
constexpr quint32 destroyMessage = 0x0082;
constexpr quint32 systemCommandMessage = 0x0112;
constexpr quintptr moveCommand = 0xf010;
constexpr quintptr sizeCommand = 0xf000;
}

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>

namespace {
class WindowsOperations final : public WindowsWindowMoveLoop::NativeOperations
{
public:
    bool install(quintptr window, WindowsWindowMoveLoop *owner) override
    {
        return SetWindowSubclass(reinterpret_cast<HWND>(window), procedure,
                                 reinterpret_cast<UINT_PTR>(owner),
                                 reinterpret_cast<DWORD_PTR>(owner)) != FALSE;
    }
    void remove(quintptr window, WindowsWindowMoveLoop *owner) override
    {
        RemoveWindowSubclass(reinterpret_cast<HWND>(window), procedure,
                             reinterpret_cast<UINT_PTR>(owner));
    }
    qintptr forward(quintptr window, quint32 message, quintptr wParam, qintptr lParam) override
    {
        return DefSubclassProc(reinterpret_cast<HWND>(window), message, wParam, lParam);
    }
    void setCursorPosition(int x, int y) override { SetCursorPos(x, y); }

private:
    static LRESULT CALLBACK procedure(HWND, UINT message, WPARAM wParam, LPARAM lParam,
                                      UINT_PTR, DWORD_PTR data)
    {
        return reinterpret_cast<WindowsWindowMoveLoop *>(data)->dispatch(message, wParam, lParam);
    }
};
}
#endif

WindowsWindowMoveLoop::WindowsWindowMoveLoop(std::function<bool()> enabled,
                                           std::function<void(bool)> activeChanged,
                                           std::unique_ptr<NativeOperations> operations)
    : m_operations(std::move(operations)), m_enabled(std::move(enabled)),
      m_activeChanged(std::move(activeChanged))
{
#if defined(Q_OS_WIN)
    if (!m_operations && QGuiApplication::platformName() == QStringLiteral("windows"))
        m_operations = std::make_shared<WindowsOperations>();
#endif
}

WindowsWindowMoveLoop::~WindowsWindowMoveLoop()
{
    detach();
}

void WindowsWindowMoveLoop::setWindow(QWindow *window)
{
    if (!m_operations || m_window == window) return;
    detach();
    if (m_window) m_window->removeEventFilter(this);
    m_window = window;
    if (m_window) m_window->installEventFilter(this);
    attach();
}

void WindowsWindowMoveLoop::setAspectRatioProvider(std::function<double()> provider)
{
    m_aspectRatioProvider = std::move(provider);
}

bool WindowsWindowMoveLoop::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_window && event->type() == QEvent::PlatformSurface) {
        const auto type = static_cast<QPlatformSurfaceEvent *>(event)->surfaceEventType();
        if (type == QPlatformSurfaceEvent::SurfaceCreated) attach();
        else detach();
    }
    return QObject::eventFilter(watched, event);
}

void WindowsWindowMoveLoop::attach()
{
    if (!m_operations || m_handle || !m_window || !m_window->handle()) return;
    const auto handle = static_cast<quintptr>(m_window->winId());
    if (m_operations->install(handle, this)) m_handle = handle;
}

void WindowsWindowMoveLoop::detach()
{
    if (const auto handle = std::exchange(m_handle, 0)) m_operations->remove(handle, this);
}

qintptr WindowsWindowMoveLoop::dispatch(quint32 message, quintptr wParam, qintptr lParam)
{
    const auto operations = m_operations;
    const auto handle = m_handle;
    if (message == destroyMessage) detach();
#if defined(Q_OS_WIN)
    if (message == WM_SIZING && lParam != 0 && m_aspectRatioProvider && m_enabled()
        && (GetKeyState(VK_SHIFT) & 0x8000) == 0) {
        const double ratio = m_aspectRatioProvider();
        if (ratio > 0.1 && ratio < 10.0) {
            HWND hwnd = reinterpret_cast<HWND>(handle);
            RECT wr{};
            RECT cr{};
            int frameW = 0;
            int frameH = 0;
            if (hwnd && GetWindowRect(hwnd, &wr) && GetClientRect(hwnd, &cr)) {
                frameW = std::max(0, int((wr.right - wr.left) - (cr.right - cr.left)));
                frameH = std::max(0, int((wr.bottom - wr.top) - (cr.bottom - cr.top)));
            }
            auto *rect = reinterpret_cast<RECT *>(lParam);
            constexpr int minInnerW = 320;
            constexpr int minInnerH = 180;
            int innerW = std::max(minInnerW, int(rect->right - rect->left) - frameW);
            int innerH = std::max(minInnerH, int(rect->bottom - rect->top) - frameH);
            switch (wParam) {
            case WMSZ_LEFT:
                innerH = std::max(minInnerH, int(std::lround(innerW / ratio)));
                innerW = std::max(minInnerW, int(std::lround(innerH * ratio)));
                rect->left = rect->right - (innerW + frameW);
                rect->bottom = rect->top + (innerH + frameH);
                break;
            case WMSZ_RIGHT:
                innerH = std::max(minInnerH, int(std::lround(innerW / ratio)));
                innerW = std::max(minInnerW, int(std::lround(innerH * ratio)));
                rect->right = rect->left + (innerW + frameW);
                rect->bottom = rect->top + (innerH + frameH);
                break;
            case WMSZ_TOP:
                innerW = std::max(minInnerW, int(std::lround(innerH * ratio)));
                innerH = std::max(minInnerH, int(std::lround(innerW / ratio)));
                rect->top = rect->bottom - (innerH + frameH);
                rect->right = rect->left + (innerW + frameW);
                break;
            case WMSZ_BOTTOM:
                innerW = std::max(minInnerW, int(std::lround(innerH * ratio)));
                innerH = std::max(minInnerH, int(std::lround(innerW / ratio)));
                rect->bottom = rect->top + (innerH + frameH);
                rect->right = rect->left + (innerW + frameW);
                break;
            case WMSZ_TOPLEFT:
                innerH = std::max(minInnerH, int(std::lround(innerW / ratio)));
                innerW = std::max(minInnerW, int(std::lround(innerH * ratio)));
                rect->left = rect->right - (innerW + frameW);
                rect->top = rect->bottom - (innerH + frameH);
                break;
            case WMSZ_TOPRIGHT:
                innerH = std::max(minInnerH, int(std::lround(innerW / ratio)));
                innerW = std::max(minInnerW, int(std::lround(innerH * ratio)));
                rect->right = rect->left + (innerW + frameW);
                rect->top = rect->bottom - (innerH + frameH);
                break;
            case WMSZ_BOTTOMLEFT:
                innerH = std::max(minInnerH, int(std::lround(innerW / ratio)));
                innerW = std::max(minInnerW, int(std::lround(innerH * ratio)));
                rect->left = rect->right - (innerW + frameW);
                rect->bottom = rect->top + (innerH + frameH);
                break;
            case WMSZ_BOTTOMRIGHT:
                innerH = std::max(minInnerH, int(std::lround(innerW / ratio)));
                innerW = std::max(minInnerW, int(std::lround(innerH * ratio)));
                rect->right = rect->left + (innerW + frameW);
                rect->bottom = rect->top + (innerH + frameH);
                break;
            default:
                break;
            }
            return 1;
        }
    }
#endif
    const auto command = wParam & 0xfff0;
    if (message != systemCommandMessage || (command != moveCommand && command != sizeCommand)
        || !m_enabled())
        return operations->forward(handle, message, wParam, lParam);
    const QPointer<WindowsWindowMoveLoop> self(this);
    m_activeChanged(true);
    if (wParam & 0x000f)
        operations->setCursorPosition(static_cast<qint16>(lParam & 0xffff),
                                      static_cast<qint16>((lParam >> 16) & 0xffff));
    const auto result = operations->forward(handle, message, wParam, lParam);
    if (self) m_activeChanged(false);
    return result;
}
