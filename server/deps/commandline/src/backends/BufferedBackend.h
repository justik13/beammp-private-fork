#pragma once

#include "Backend.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

namespace lk {

class BufferedBackend : public Backend {
public:
    explicit BufferedBackend(const std::string& prompt);
    ~BufferedBackend() override;

    bool has_command() const override;
    void write(const std::string& str) override;
    std::string get_command() override;
    bool history_enabled() const override;
    void enable_history() override;
    void disable_history() override;
    void set_history_limit(size_t count) override;
    size_t history_size() const override;
    void clear_history() override;
    const std::vector<std::string>& history() const override;
    void set_history(const std::vector<std::string>& history) override;
    void set_prompt(const std::string& p) override;
    std::string prompt() const override;
    void enable_key_debug() override;
    void disable_key_debug() override;
    void request_stop() override;

private:
    struct SharedState {
        std::atomic<bool> shutdown { false };
        mutable std::mutex cmd_mtx {};
        std::deque<std::string> input_queue {};
        std::mutex cb_mtx {};
        std::mutex done_mtx {};
        std::condition_variable done_cv {};
        bool done { false };
    };

    static void thread_main(std::shared_ptr<SharedState> state, BufferedBackend* self);

    mutable std::mutex m_out_mtx {};
    mutable std::mutex m_prompt_mtx {};
    std::shared_ptr<SharedState> m_state;
    std::string m_prompt;
    std::thread m_thread;
};

}
