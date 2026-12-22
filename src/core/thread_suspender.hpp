#pragma once

#include <windows.h>

#include <tlhelp32.h>

#include <cstddef>
#include <limits>
#include <vector>

namespace jst::core {

class ThreadSuspender final {
public:
    explicit ThreadSuspender(DWORD desiredAccess = THREAD_SUSPEND_RESUME) {
        const DWORD currentThreadId = GetCurrentThreadId();
        const DWORD currentProcessId = GetCurrentProcessId();

        struct SnapshotGuard final {
            HANDLE handle = INVALID_HANDLE_VALUE;

            ~SnapshotGuard() noexcept {
                if (handle != INVALID_HANDLE_VALUE) {
                    CloseHandle(handle);
                }
            }
        };

        std::vector<DWORD> threadIds;
        {
            SnapshotGuard snapshot{.handle = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)};
            if (snapshot.handle == INVALID_HANDLE_VALUE) {
                return;
            }

            THREADENTRY32 entry{};
            entry.dwSize = sizeof(entry);
            if (!Thread32First(snapshot.handle, &entry)) {
                return;
            }
            do {
                if (entry.th32OwnerProcessID == currentProcessId &&
                    entry.th32ThreadID != currentThreadId) {
                    threadIds.push_back(entry.th32ThreadID);
                }
                entry.dwSize = sizeof(entry);
            } while (Thread32Next(snapshot.handle, &entry));
        }

        // Reserve before suspending so we never allocate on the heap while
        // another thread may be suspended holding the heap lock.
        m_threads.reserve(threadIds.size());
        const DWORD access = desiredAccess | THREAD_SUSPEND_RESUME;
        for (const DWORD threadId : threadIds) {
            HANDLE thread = OpenThread(access, FALSE, threadId);
            if (!thread) {
                continue;
            }
            if (SuspendThread(thread) != std::numeric_limits<DWORD>::max()) {
                m_threads.push_back(thread);
            } else {
                CloseHandle(thread);
            }
        }
    }

    ~ThreadSuspender() {
        // Resume every thread before closing handles so hooked CloseHandle
        // never runs while another thread is still suspended.
        for (HANDLE thread : m_threads) {
            ResumeThread(thread);
        }
        for (HANDLE thread : m_threads) {
            CloseHandle(thread);
        }
    }

    ThreadSuspender(const ThreadSuspender&) = delete;
    ThreadSuspender& operator=(const ThreadSuspender&) = delete;

    [[nodiscard]] size_t SuspendedCount() const noexcept { return m_threads.size(); }

    [[nodiscard]] const std::vector<HANDLE>& Threads() const noexcept { return m_threads; }

private:
    std::vector<HANDLE> m_threads;
};

} // namespace jst::core
