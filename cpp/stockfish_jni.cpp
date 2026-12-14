/*
 * JNI bridge for official Stockfish 17 (tag sf_17, GPLv3).
 *
 * Runs Stockfish's official UCIEngine::loop() in-process on a dedicated native worker thread,
 * redirecting std::cin and std::cout through thread-safe blocking streambuf queues so Kotlin
 * communicates over the real, complete UCI protocol without fork()/exec().
 */

#include <jni.h>
#include <android/log.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <streambuf>
#include <string>
#include <thread>
#include <vector>

#include "bitboard.h"
#include "misc.h"
#include "position.h"
#include "tune.h"
#include "types.h"
#include "uci.h"

#define LOG_TAG "StockfishJNI"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

class BlockingInputStreambuf : public std::streambuf {
public:
    void pushLine(const std::string& line) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_) return;
            queue_.push_back(line + "\n");
        }
        cv_.notify_one();
    }

    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

protected:
    int_type underflow() override {
        if (gptr() < egptr()) {
            return traits_type::to_int_type(*gptr());
        }
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this]() { return closed_ || !queue_.empty(); });
        if (queue_.empty()) {
            return traits_type::eof();
        }
        current_ = std::move(queue_.front());
        queue_.pop_front();
        setg(&current_[0], &current_[0], &current_[0] + current_.size());
        return traits_type::to_int_type(*gptr());
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    std::string current_;
    bool closed_ = false;
};

class BlockingOutputStreambuf : public std::streambuf {
public:
    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!pending_.empty()) {
                lines_.push_back(std::move(pending_));
                pending_.clear();
            }
            closed_ = true;
        }
        cv_.notify_all();
    }

    bool popLine(std::string& outLine, int64_t timeoutMs) {
        std::unique_lock<std::mutex> lock(mutex_);
        auto predicate = [this]() { return !lines_.empty() || closed_; };
        if (timeoutMs <= 0) {
            cv_.wait(lock, predicate);
        } else {
            if (!cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), predicate)) {
                return false;
            }
        }
        if (lines_.empty()) {
            return false;
        }
        outLine = std::move(lines_.front());
        lines_.pop_front();
        return true;
    }

protected:
    int_type overflow(int_type ch) override {
        if (ch == traits_type::eof()) {
            return traits_type::not_eof(ch);
        }
        char c = static_cast<char>(ch);
        std::lock_guard<std::mutex> lock(mutex_);
        if (c == '\n') {
            if (!pending_.empty() && pending_.back() == '\r') {
                pending_.pop_back();
            }
            lines_.push_back(std::move(pending_));
            pending_.clear();
            cv_.notify_one();
        } else {
            pending_.push_back(c);
        }
        return ch;
    }

    std::streamsize xsputn(const char* s, std::streamsize count) override {
        std::lock_guard<std::mutex> lock(mutex_);
        bool emitted = false;
        for (std::streamsize i = 0; i < count; ++i) {
            char c = s[i];
            if (c == '\n') {
                if (!pending_.empty() && pending_.back() == '\r') {
                    pending_.pop_back();
                }
                lines_.push_back(std::move(pending_));
                pending_.clear();
                emitted = true;
            } else {
                pending_.push_back(c);
            }
        }
        if (emitted) {
            cv_.notify_all();
        }
        return count;
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::string> lines_;
    std::string pending_;
    bool closed_ = false;
};

std::mutex gLifecycleMutex;
std::once_flag gStaticInitOnce;
std::unique_ptr<BlockingInputStreambuf> gInBuf;
std::unique_ptr<BlockingOutputStreambuf> gOutBuf;
std::streambuf* gOrigCinBuf = nullptr;
std::streambuf* gOrigCoutBuf = nullptr;
std::thread gEngineThread;
std::atomic<bool> gRunning{false};

void shutdownLocked() {
    if (!gRunning.load() && !gEngineThread.joinable()) {
        return;
    }
    if (gInBuf) {
        gInBuf->pushLine("stop");
        gInBuf->pushLine("quit");
        gInBuf->close();
    }
    if (gEngineThread.joinable()) {
        gEngineThread.join();
    }
    if (gOrigCinBuf) {
        std::cin.rdbuf(gOrigCinBuf);
        gOrigCinBuf = nullptr;
    }
    if (gOrigCoutBuf) {
        std::cout.rdbuf(gOrigCoutBuf);
        gOrigCoutBuf = nullptr;
    }
    if (gOutBuf) {
        gOutBuf->close();
    }
    gInBuf.reset();
    gOutBuf.reset();
    gRunning.store(false);
}

}  // namespace

extern "C" {

JNIEXPORT jboolean JNICALL
Java_com_example_bot_stockfish_StockfishNativeBridge_nativeStart(
    JNIEnv* env,
    jobject /* thiz */,
    jstring jWorkingDir
) {
    std::lock_guard<std::mutex> lock(gLifecycleMutex);
    if (gRunning.load()) {
        return JNI_TRUE;
    }

    std::string workingDir;
    if (jWorkingDir != nullptr) {
        const char* chars = env->GetStringUTFChars(jWorkingDir, nullptr);
        if (chars != nullptr) {
            workingDir.assign(chars);
            env->ReleaseStringUTFChars(jWorkingDir, chars);
        }
    }

    std::call_once(gStaticInitOnce, []() {
        Stockfish::Bitboards::init();
        Stockfish::Position::init();
    });

    gInBuf = std::make_unique<BlockingInputStreambuf>();
    gOutBuf = std::make_unique<BlockingOutputStreambuf>();
    gOrigCinBuf = std::cin.rdbuf(gInBuf.get());
    gOrigCoutBuf = std::cout.rdbuf(gOutBuf.get());
    std::cin.clear();
    std::cout.clear();

    // Passing "<workingDir>/stockfish" as argv[0] makes Stockfish's binaryDirectory
    // resolve directly to the verified NNUE folder so EvalFile & EvalFileSmall load cleanly.
    std::string fakeExePath = workingDir.empty() ? "stockfish" : (workingDir + "/stockfish");

    gRunning.store(true);
    gEngineThread = std::thread([fakeExePath]() {
        try {
            LOGI("Starting official Stockfish 17 UCIEngine loop (dir=%s)", fakeExePath.c_str());
            std::vector<char> arg0(fakeExePath.begin(), fakeExePath.end());
            arg0.push_back('\0');
            char* argv[] = { arg0.data(), nullptr };

            Stockfish::UCIEngine uci(1, argv);
            Stockfish::Tune::init(uci.engine_options());
            uci.loop();
            LOGI("Stockfish 17 UCIEngine loop exited cleanly.");
        } catch (const std::exception& ex) {
            LOGE("Stockfish 17 exception: %s", ex.what());
        } catch (...) {
            LOGE("Stockfish 17 unknown native exception.");
        }
        if (gOutBuf) {
            gOutBuf->close();
        }
        gRunning.store(false);
    });

    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_example_bot_stockfish_StockfishNativeBridge_nativeSendCommand(
    JNIEnv* env,
    jobject /* thiz */,
    jstring jCommand
) {
    if (!gRunning.load() || jCommand == nullptr) {
        return JNI_FALSE;
    }
    const char* chars = env->GetStringUTFChars(jCommand, nullptr);
    if (chars == nullptr) {
        return JNI_FALSE;
    }
    std::string cmd(chars);
    env->ReleaseStringUTFChars(jCommand, chars);

    BlockingInputStreambuf* inBuf = nullptr;
    {
        std::lock_guard<std::mutex> lock(gLifecycleMutex);
        inBuf = gInBuf.get();
    }
    if (inBuf == nullptr) {
        return JNI_FALSE;
    }
    inBuf->pushLine(cmd);
    return JNI_TRUE;
}

JNIEXPORT jstring JNICALL
Java_com_example_bot_stockfish_StockfishNativeBridge_nativeReadLine(
    JNIEnv* env,
    jobject /* thiz */,
    jlong timeoutMs
) {
    BlockingOutputStreambuf* outBuf = nullptr;
    {
        std::lock_guard<std::mutex> lock(gLifecycleMutex);
        outBuf = gOutBuf.get();
    }
    if (outBuf == nullptr) {
        return nullptr;
    }
    std::string line;
    if (!outBuf->popLine(line, static_cast<int64_t>(timeoutMs))) {
        return nullptr;
    }
    return env->NewStringUTF(line.c_str());
}

JNIEXPORT jboolean JNICALL
Java_com_example_bot_stockfish_StockfishNativeBridge_nativeIsRunning(
    JNIEnv* /* env */,
    jobject /* thiz */
) {
    return gRunning.load() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_example_bot_stockfish_StockfishNativeBridge_nativeShutdown(
    JNIEnv* /* env */,
    jobject /* thiz */
) {
    std::lock_guard<std::mutex> lock(gLifecycleMutex);
    shutdownLocked();
}

}  // extern "C"
