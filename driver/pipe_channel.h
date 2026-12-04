// SPDX-License-Identifier: MS-PL
#pragma once

// Host-side Win32 transport used by the Frame Pipe listener.
// Not part of the portable wire codec. One thread and one operation per Pipe.
#include <windows.h>
#include "lumaidd/protocol/pipe_protocol.h"

namespace lumaidd::driver::pipe {
namespace wire = lumaidd::protocol::ipc;

class Handle {
public:
    explicit Handle(HANDLE value = nullptr) noexcept : m_value(value) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (Get()) CloseHandle(m_value); }
    HANDLE Get() const noexcept { return m_value == INVALID_HANDLE_VALUE ? nullptr : m_value; }
private:
    HANDLE m_value;
};

class Channel {
public:
    Channel(HANDLE file, HANDLE stop = nullptr) noexcept : m_file(file), m_stop(stop) {}
    bool Valid() const noexcept { return m_event.Get() != nullptr; }
    DWORD Connect() noexcept {
        return Transfer(Operation::Connect, nullptr, 0, INFINITE, nullptr);
    }
    DWORD Send(const wire::Message& msg, DWORD ms) noexcept {
        wire::Packet p;
        if (!wire::Encode(msg, p)) return ERROR_INVALID_DATA;
        DWORD count = 0;
        const auto result = Transfer(Operation::Write, p.bytes.data(), static_cast<DWORD>(p.size), ms, &count);
        return result == ERROR_SUCCESS && count != p.size ? ERROR_WRITE_FAULT : result;
    }
    DWORD Receive(wire::Message& msg, DWORD ms) noexcept {
        wire::Packet p;
        DWORD count = 0;
        const auto result = Transfer(Operation::Read, p.bytes.data(), static_cast<DWORD>(p.bytes.size()), ms, &count);
        if (result != ERROR_SUCCESS) return result;
        return wire::Decode({p.bytes.data(), count}, msg) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
    }
private:
    enum class Operation { Connect, Read, Write };
    DWORD Transfer(Operation op, void* buffer, DWORD size, DWORD timeout, DWORD* count) noexcept {
        OVERLAPPED ov{};
        ov.hEvent = m_event.Get();
        if (!ResetEvent(ov.hEvent)) return GetLastError();
        BOOL done;
        if (op == Operation::Connect) done = ConnectNamedPipe(m_file, &ov);
        else if (op == Operation::Read) done = ReadFile(m_file, buffer, size, nullptr, &ov);
        else done = WriteFile(m_file, buffer, size, nullptr, &ov);
        if (done) {
            if (count && !GetOverlappedResult(m_file, &ov, count, FALSE)) return GetLastError();
            return ERROR_SUCCESS;
        }
        const DWORD error = GetLastError();
        if (op == Operation::Connect && error == ERROR_PIPE_CONNECTED) return ERROR_SUCCESS;
        if (error != ERROR_IO_PENDING) return error;

        HANDLE waits[2]{ov.hEvent};
        DWORD n = 1;
        if (m_stop) waits[n++] = m_stop;
        const DWORD wait = WaitForMultipleObjects(n, waits, FALSE, timeout);
        DWORD transferred = 0;
        if (wait != WAIT_OBJECT_0) {
            CancelIoEx(m_file, &ov);
            // Even cancellation racing a successful completion must drain the
            // operation before its stack OVERLAPPED/buffer can go out of scope.
            GetOverlappedResult(m_file, &ov, &transferred, TRUE);
            return wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_OPERATION_ABORTED;
        }
        if (!GetOverlappedResult(m_file, &ov, &transferred, FALSE)) return GetLastError();
        if (count) *count = transferred;
        return ERROR_SUCCESS;
    }
    HANDLE m_file, m_stop; // borrowed
    Handle m_event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
};
} // namespace lumaidd::driver::pipe
