#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// What the debug view shows: how many frames a second capture gets from the game and Unishade shows, and how long
// Unishade works on each. Counted from the frames Unishade shows, each with the serial of the game's frame in it,
// which goes up by one for every frame capture gets, shown or not. Frames the system drops before capture gets them
// are not counted, so the game may draw more than this says.
struct FrameStats
{
    static constexpr size_t kSeconds = 60; // of frame rates kept for the graph
    static constexpr size_t kFrames = 120; // frame times kept

    struct Second
    {
        float game = 0;
        float shown = 0;
    };

    // False until the first second is counted.
    bool ready = false;
    double gameFps = 0;
    double shownFps = 0;
    // Shown frames with a new frame of the game in them. The rest show the same one again, as the menu's renders do.
    double freshFps = 0;
    double averageMs = 0;
    double worstMs = 0;
    // How old the game's picture is when it is shown, from when capture got it, over the frames with a new one. 0
    // when none of the last second's came with a capture time.
    double latencyMs = 0;

    // A frame was shown at time, in seconds, after milliseconds of work. captured is when capture got the game's
    // picture in it, on the same clock, or 0 when that is not known.
    void Shown(double time, uint64_t serial, double milliseconds, double captured)
    {
        // Capture started over, or nothing was shown for a while, as when the game is behind another window: the
        // time in between says nothing about either rate.
        if (!counting || serial < lastSerial || time - lastTime > 1.0)
        {
            counting = true;
            start = time;
            startSerial = serial;
            shown = fresh = 0;
            sumMs = peakMs = 0;
            latencies = 0;
            sumLatencyMs = 0;
        }
        else
        {
            ++shown;
            fresh += serial != lastSerial;
            sumMs += milliseconds;
            peakMs = std::max(peakMs, milliseconds);
            // A frame shown again, as the menu's renders do, would only add the time it waited.
            if (serial != lastSerial && captured > 0)
            {
                ++latencies;
                sumLatencyMs += std::max(time - captured, 0.0) * 1000;
            }
        }
        lastSerial = serial;
        lastTime = time;
        frames[frameCount++ % kFrames] = static_cast<float>(milliseconds);

        const double elapsed = time - start;
        if (elapsed < 1.0)
            return;
        ready = true;
        gameFps = static_cast<double>(serial - startSerial) / elapsed;
        shownFps = shown / elapsed;
        freshFps = fresh / elapsed;
        averageMs = shown ? sumMs / shown : 0;
        worstMs = peakMs;
        latencyMs = latencies ? sumLatencyMs / latencies : 0;
        seconds[secondCount++ % kSeconds] = { static_cast<float>(gameFps), static_cast<float>(shownFps) };
        start = time;
        startSerial = serial;
        shown = fresh = 0;
        sumMs = peakMs = 0;
        latencies = 0;
        sumLatencyMs = 0;
    }

    // The share of the game's frames that were never shown, in percent.
    double SkippedPercent() const
    {
        return gameFps > 0 ? std::clamp((gameFps - freshFps) / gameFps * 100.0, 0.0, 100.0) : 0.0;
    }

    size_t Seconds() const
    {
        return std::min(secondCount, kSeconds);
    }

    // The frame rates of a second, the oldest kept at 0.
    Second SecondAt(size_t index) const
    {
        return seconds[(secondCount - Seconds() + index) % kSeconds];
    }

    size_t Frames() const
    {
        return std::min(frameCount, kFrames);
    }

    // The milliseconds of a frame, the oldest kept at 0.
    float FrameAt(size_t index) const
    {
        return frames[(frameCount - Frames() + index) % kFrames];
    }

private:
    bool counting = false;
    double start = 0;
    double lastTime = 0;
    uint64_t startSerial = 0;
    uint64_t lastSerial = 0;
    int shown = 0;
    int fresh = 0;
    double sumMs = 0;
    double peakMs = 0;
    int latencies = 0;
    double sumLatencyMs = 0;
    std::array<Second, kSeconds> seconds{};
    size_t secondCount = 0;
    std::array<float, kFrames> frames{};
    size_t frameCount = 0;
};

// The frames shown while the debug view shows, which it saves as a CSV file with a row for each: when the frame was
// shown, the serial of the game's frame in it, how long Unishade worked on it, how old the game's picture was, and how
// long the graphics card worked on each effect. Only the newest are kept, and none while the view is off, since they
// take a few megabytes.
struct FrameHistory
{
    static constexpr size_t kFrames = 14400; // a minute at 240 frames a second, four at 60

    // A frame was shown, as FrameStats::Shown takes it.
    void Shown(double time, uint64_t serial, double milliseconds, double captured)
    {
        if (frames.empty())
            frames.resize(kFrames);
        // Only a new picture has an age. Shown again, as the menu's renders do, it would only add the time it waited.
        const bool fresh = count > 0 && serial != lastSerial && captured > 0;
        lastSerial = serial;
        const size_t slot = count++ % kFrames;
        frames[slot] = { time, serial, static_cast<float>(milliseconds), fresh ? static_cast<float>(std::max(time - captured, 0.0) * 1000) : -1 };
        std::fill_n(gpu.begin() + static_cast<std::ptrdiff_t>(slot * effects.size()), effects.size(), 0.0f);
    }

    // How long the graphics card worked on an effect in the frame shown last. An effect has a column from the first
    // time it is named, which it keeps while frames are kept, so turning effects on and off loses no frame: the frames
    // an effect did not run in have nothing in its column.
    void Gpu(std::string_view effect, float milliseconds)
    {
        if (!count)
            return;
        size_t column = static_cast<size_t>(std::find(effects.begin(), effects.end(), effect) - effects.begin());
        if (column == effects.size())
        {
            // Every frame's row gets room for it.
            std::vector<float> wider(kFrames * (column + 1));
            for (size_t frame = 0; frame < kFrames && column; ++frame)
                std::copy_n(gpu.begin() + static_cast<std::ptrdiff_t>(frame * column), column, wider.begin() + static_cast<std::ptrdiff_t>(frame * (column + 1)));
            gpu = std::move(wider);
            effects.emplace_back(effect);
        }
        gpu[(count - 1) % kFrames * effects.size() + column] = milliseconds;
    }

    // Forgets every frame and effect, and gives their memory back.
    void Clear()
    {
        *this = {};
    }

    size_t Frames() const
    {
        return std::min(count, kFrames);
    }

    // The frames kept, oldest first, under a line that names the columns: seconds since the first of them, the game's
    // frame, the milliseconds of work, the milliseconds the picture was old, left empty for a picture shown again or
    // one without a capture time, and the milliseconds of each effect, left empty where it did not run.
    std::string Csv() const
    {
        std::string text = "time_s,frame,work_ms,latency_ms";
        for (const std::string& effect : effects)
            text += "," + Quoted("gpu_ms " + effect);
        text += "\n";
        const size_t kept = Frames(), first = (count - kept) % kFrames;
        text.reserve(text.size() + kept * (32 + 8 * effects.size()));
        char number[32];
        const auto add = [&](const char* format, double value) { text.append(number, static_cast<size_t>(std::snprintf(number, sizeof(number), format, value))); };
        for (size_t i = 0; i < kept; ++i)
        {
            const size_t slot = (first + i) % kFrames;
            const Frame& frame = frames[slot];
            add("%.4f,", frame.time - frames[first].time);
            text.append(number, static_cast<size_t>(std::snprintf(number, sizeof(number), "%llu,", static_cast<unsigned long long>(frame.serial))));
            add("%.3f,", frame.work);
            if (frame.latency >= 0)
                add("%.3f", frame.latency);
            for (size_t column = 0; column < effects.size(); ++column)
            {
                text += ',';
                if (const float milliseconds = gpu[slot * effects.size() + column]; milliseconds > 0)
                    add("%.3f", milliseconds);
            }
            text += "\n";
        }
        return text;
    }

private:
    struct Frame
    {
        double time = 0;
        uint64_t serial = 0;
        float work = 0;
        float latency = -1; // or below 0 when it is not known
    };

    // A field in quotes when it has a comma, a quote or a line break in it, as effects' names can.
    static std::string Quoted(const std::string& field)
    {
        if (field.find_first_of(",\"\r\n") == std::string::npos)
            return field;
        std::string quoted = "\"";
        for (const char c : field)
        {
            if (c == '"')
                quoted += '"';
            quoted += c;
        }
        return quoted + '"';
    }

    std::vector<Frame> frames;        // kFrames of them once the first is shown, written round and round
    std::vector<std::string> effects; // the columns after the first four
    std::vector<float> gpu;           // for each of the frames, a value for each of the effects
    size_t count = 0;                 // frames shown since the last Clear
    uint64_t lastSerial = 0;
};
