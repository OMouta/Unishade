#include "app/watchdog.h"
#include "app/log.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace watchdog
{
namespace
{
using Clock = std::chrono::steady_clock;

// Windows takes a window for hung after five seconds without messages, and so does this.
constexpr auto kStuck = std::chrono::seconds(5);
// While the loop stays stuck, the log says so again this often, with where the main thread is by then.
constexpr auto kRepeat = std::chrono::seconds(30);

std::mutex mutex;
std::condition_variable wake;
const char* stage = "starting";
std::string detail;
Clock::time_point stageSince = Clock::now();
Clock::time_point beat = Clock::now();
bool stopping = false;
std::thread watcher;
#ifdef _WIN32
HANDLE mainThread = nullptr;
#endif

double Seconds(Clock::duration duration)
{
    return std::chrono::duration<double>(duration).count();
}

void Watch(const std::function<void(bool)>& stuck)
{
    bool reported = false;
    Clock::time_point stuckSince, nextReport;
    std::unique_lock lock(mutex);
    while (!stopping)
    {
        wake.wait_for(lock, std::chrono::seconds(1));
        if (stopping)
            break;
        const Clock::time_point now = Clock::now();
        if (now - beat < kStuck)
        {
            if (reported)
            {
                reported = false;
                lock.unlock();
                Log(LogLevel::Info, "The main loop came round again after about %.0f s.", Seconds(now - stuckSince));
                stuck(false);
                lock.lock();
            }
            continue;
        }
        if (reported && now < nextReport)
            continue;
        if (!reported)
            stuckSince = beat;
        const std::string what = detail.empty() ? stage : std::string(stage) + " (" + detail + ")";
        const double inStage = Seconds(now - stageSince);
        lock.unlock();
        Log(LogLevel::Info, "The main loop has not come round for %.0f s. The main thread has been %s for %.1f s.", Seconds(now - stuckSince),
            what.c_str(), inStage);
#ifdef _WIN32
        if (mainThread)
            LogStack(mainThread);
#endif
        if (!reported)
            stuck(true);
        lock.lock();
        reported = true;
        nextReport = now + kRepeat;
    }
}
} // namespace

void Stage(const char* name, const std::string& about)
{
    std::lock_guard lock(mutex);
    stage = name;
    detail = about;
    stageSince = Clock::now();
}

void Beat()
{
    std::lock_guard lock(mutex);
    beat = Clock::now();
}

void Start(std::function<void(bool stuck)> stuck)
{
#ifdef _WIN32
    mainThread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
    if (!mainThread)
        Log(LogLevel::Info, "The main thread's stack cannot be read if it gets stuck: error %lu.", GetLastError());
#endif
    Beat();
    stopping = false;
    watcher = std::thread(Watch, std::move(stuck));
}

void Stop()
{
    {
        std::lock_guard lock(mutex);
        stopping = true;
    }
    wake.notify_all();
    if (watcher.joinable())
        watcher.join();
#ifdef _WIN32
    if (mainThread)
        CloseHandle(mainThread);
    mainThread = nullptr;
#endif
}
} // namespace watchdog
