#include "BufferedBackend.h"
#include <chrono>
#include <iostream>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <poll.h>
#include <unistd.h>
#endif

bool lk::BufferedBackend::has_command() const {
    std::lock_guard<std::mutex> lock(m_state->cmd_mtx);
    return !m_state->input_queue.empty();
}
void lk::BufferedBackend::write(const std::string& str) {
    std::lock_guard<std::mutex> lock(m_out_mtx);
    std::cout << str << std::endl;
    if (on_write) {
        on_write(str);
    }
}
std::string lk::BufferedBackend::get_command() {
    std::lock_guard<std::mutex> lock(m_state->cmd_mtx);
    auto cmd = std::move(m_state->input_queue.front());
    m_state->input_queue.pop_front();
    return cmd;
}
bool lk::BufferedBackend::history_enabled() const {
    return false;
}
void lk::BufferedBackend::enable_history() {
}
void lk::BufferedBackend::disable_history() {
}
void lk::BufferedBackend::set_history_limit(size_t) {
}
size_t lk::BufferedBackend::history_size() const {
    return 0;
}
void lk::BufferedBackend::clear_history() {
}
const std::vector<std::string>& lk::BufferedBackend::history() const {
    static const std::vector<std::string> empty_vec {};
    return empty_vec;
}
void lk::BufferedBackend::set_history(const std::vector<std::string>&) {
}

void lk::BufferedBackend::set_prompt(const std::string& p) {
    std::lock_guard<std::mutex> lock(m_prompt_mtx);
    m_prompt = p;
}

std::string lk::BufferedBackend::prompt() const {
    std::lock_guard<std::mutex> lock(m_prompt_mtx);
    return m_prompt;
}
void lk::BufferedBackend::enable_key_debug() {
}
void lk::BufferedBackend::disable_key_debug() {
}
void lk::BufferedBackend::request_stop() {
    m_state->shutdown.store(true, std::memory_order_release);
}
lk::BufferedBackend::BufferedBackend(const std::string& prompt)
    : m_state(std::make_shared<SharedState>()) {
    {
        std::lock_guard<std::mutex> lock(m_prompt_mtx);
        m_prompt = prompt;
    }
    std::shared_ptr<SharedState> state = m_state;
    BufferedBackend* self = this;
    m_thread = std::thread([state, self] { thread_main(state, self); });
}
lk::BufferedBackend::~BufferedBackend() {
    m_state->shutdown.store(true, std::memory_order_release);
    if (!m_thread.joinable()) {
        return;
    }
    if (m_thread.get_id() == std::this_thread::get_id()) {
        m_thread.detach();
        return;
    }
    {
        // Wait for any in-flight on_command(*self) to finish before destroying this object.
        std::lock_guard<std::mutex> cb_lock(m_state->cb_mtx);
    }
#if defined(_WIN32)
    CancelSynchronousIo(reinterpret_cast<HANDLE>(m_thread.native_handle()));
#endif
    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(m_state->done_mtx);
        finished = m_state->done_cv.wait_for(
            lock,
            std::chrono::milliseconds(500),
            [this] { return m_state->done; });
    }
    if (finished) {
        m_thread.join();
    } else {
        m_thread.detach();
    }
}
void lk::BufferedBackend::thread_main(std::shared_ptr<SharedState> state, BufferedBackend* self) {
    struct DoneNotifier {
        std::shared_ptr<SharedState> st;
        explicit DoneNotifier(std::shared_ptr<SharedState> s)
            : st(std::move(s)) { }
        ~DoneNotifier() {
            {
                std::lock_guard<std::mutex> lock(st->done_mtx);
                st->done = true;
            }
            st->done_cv.notify_all();
        }
    } notifier(state);

    std::string str;
    while (!state->shutdown.load(std::memory_order_acquire)) {
        if (std::cin.rdbuf() != nullptr && std::cin.rdbuf()->in_avail() == 0) {
#if defined(_WIN32)
            HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
            if (hIn == nullptr || hIn == INVALID_HANDLE_VALUE) {
                break;
            }
            if (GetFileType(hIn) == FILE_TYPE_PIPE) {
                bool ready = false;
                while (!state->shutdown.load(std::memory_order_acquire)) {
                    DWORD avail = 0;
                    if (!PeekNamedPipe(hIn, nullptr, 0, nullptr, &avail, nullptr)) {
                        return;
                    }
                    if (avail > 0) {
                        ready = true;
                        break;
                    }
                    Sleep(25);
                }
                if (!ready || state->shutdown.load(std::memory_order_acquire)) {
                    break;
                }
            }
#else
            bool ready = false;
            while (!state->shutdown.load(std::memory_order_acquire)) {
                struct pollfd pfd {};
                pfd.fd = STDIN_FILENO;
                pfd.events = POLLIN;
                const int rc = ::poll(&pfd, 1, 100);
                if (rc < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    return;
                }
                if (rc > 0) {
                    if ((pfd.revents & POLLIN) != 0) {
                        ready = true;
                        break;
                    }
                    if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
                        return;
                    }
                }
            }
            if (!ready || state->shutdown.load(std::memory_order_acquire)) {
                break;
            }
#endif
        }
        if (!std::getline(std::cin, str)) {
            break;
        }
        if (state->shutdown.load(std::memory_order_acquire)) {
            break;
        }
        {
            std::lock_guard<std::mutex> lock(state->cmd_mtx);
            state->input_queue.push_back(str);
        }
        // Hold cb_mtx across on_command so ~BufferedBackend() cannot destroy self mid-callback.
        // request_stop() is lock-free and cmd_mtx/out_mtx are never held here.
        std::lock_guard<std::mutex> cb_lock(state->cb_mtx);
        if (state->shutdown.load(std::memory_order_acquire)) {
            break;
        }
        if (self->on_command) {
            self->on_command(*self);
        }
    }
}
