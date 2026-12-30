#pragma once

#include "android_draw/vulkan_imgui_renderer.h"
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <string>
#include <string_view>

namespace DrmAutomation
{
    inline constexpr std::string_view RotationMatrix = "0123021320310";
    inline constexpr std::string_view RapidRotations = "0123021320310012302132031001230213203100123021320310";
    inline struct
    {
        bool inject_busy = false;
        bool inject_rotation_busy = false;
        std::atomic<bool> rotation_busy_pending = false;
        uint64_t busy_injections = 0;
        uint64_t calls = 0;
        uint64_t blocking = 0;
        std::vector<int64_t> times;
        drm_mode_modeinfo mode{};
        std::chrono::steady_clock::time_point mode_query;
    } commit_test;
    inline struct
    {
        std::string_view mode;
        int round = 0;
        int rounds = 0;
        int target_orientation = -1;
        size_t step = 0;
        size_t steps = 0;
        DisplayGeometry geometry;
        uint64_t drawn = 0;
        uint64_t completed = 0;
        double fps = 0;
        std::chrono::steady_clock::time_point started;
    } progress;
    inline void (*font_setup)() = nullptr;

    inline int TestAtomicCommit(int descriptor, drm_mode_atomic *request)
    {
        int status = 0;
        if (request->flags & DRM_MODE_ATOMIC_TEST_ONLY) return ioctl(descriptor, DRM_IOCTL_MODE_ATOMIC, request);
        if (!(request->flags & DRM_MODE_ATOMIC_NONBLOCK))
        {
            ++commit_test.blocking;
            status = ioctl(descriptor, DRM_IOCTL_MODE_ATOMIC, request);
            return status;
        }
        ++commit_test.calls;
        const auto queried = std::chrono::steady_clock::now();
        if (request->count_objs == 3 && queried >= commit_test.mode_query)
        {
            const auto *objects = reinterpret_cast<const uint32_t *>(request->objs_ptr);
            drm_mode_crtc crtc{};
            crtc.crtc_id = objects[2];
            const int observed = DrmCall(descriptor, DRM_IOCTL_MODE_GETCRTC, &crtc);
            if (!observed)
            {
                if (std::memcmp(&commit_test.mode, &crtc.mode, sizeof(crtc.mode))) std::printf("DRM_TEST_MODE elapsed_ms=%lld id=%u width=%u height=%u vrefresh=%u clock_khz=%u\n", static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(queried - progress.started).count()), crtc.crtc_id, crtc.mode.hdisplay, crtc.mode.vdisplay, crtc.mode.vrefresh, crtc.mode.clock);
                commit_test.mode = crtc.mode;
            }
            commit_test.mode_query = queried + std::chrono::milliseconds(250);
        }
        if (commit_test.calls == 1 && request->count_objs == 3)
        {
            const auto *objects = reinterpret_cast<const uint32_t *>(request->objs_ptr);
            drm_mode_crtc crtc{};
            crtc.crtc_id = objects[2];
            if (!DrmCall(descriptor, DRM_IOCTL_MODE_GETCRTC, &crtc)) std::printf("DRM_TEST_CRTC id=%u width=%u height=%u vrefresh=%u clock_khz=%u htotal=%u vtotal=%u\n", crtc.crtc_id, crtc.mode.hdisplay, crtc.mode.vdisplay, crtc.mode.vrefresh, crtc.mode.clock, crtc.mode.htotal, crtc.mode.vtotal);
            const auto *counts = reinterpret_cast<const uint32_t *>(request->count_props_ptr);
            if (counts[0] == 1 && counts[1] >= 11)
            {
                const auto *values = reinterpret_cast<const uint64_t *>(request->prop_values_ptr) + counts[0];
                std::printf("DRM_TEST_PLANE id=%u fb=%llu src_width=%llu src_height=%llu dst_width=%llu dst_height=%llu\n", objects[1], static_cast<unsigned long long>(values[0]), static_cast<unsigned long long>(values[5] >> 16), static_cast<unsigned long long>(values[6] >> 16), static_cast<unsigned long long>(values[9]), static_cast<unsigned long long>(values[10]));
            }
            for (const auto object : {std::pair{objects[2], DRM_MODE_OBJECT_CRTC}, std::pair{objects[0], DRM_MODE_OBJECT_CONNECTOR}})
            {
                DrmProperties properties;
                status = properties.Read(descriptor, object.first, object.second);
                if (status)
                {
                    std::printf("DRM_TEST_PROPERTIES object=%u status=%d\n", object.first, status);
                    continue;
                }
                for (const auto &property : properties.entries)
                {
                    const std::string_view name = property.info.name;
                    if (name.starts_with("core_") || name.starts_with("llcc_") || name.starts_with("dram_") || name.find("trigger") != std::string_view::npos || name.find("expected") != std::string_view::npos || name.find("fence") != std::string_view::npos || name.find("FENCE") != std::string_view::npos || name == "ACTIVE" || name == "SKIP_CONFIG" || name == "LAYERING_IDX" || name == "USER_SCEN" || name == "DISP_MODE" || name == "DOZE_ACTIVE") std::printf("DRM_TEST_PROPERTY object=%u name=%s value=%llu\n", object.first, property.info.name, static_cast<unsigned long long>(property.value));
                }
            }
        }
        if (commit_test.inject_busy && (commit_test.calls == 2 || commit_test.rotation_busy_pending.exchange(false)))
        {
            ++commit_test.busy_injections;
            errno = EBUSY;
            return -1;
        }
        const auto started = std::chrono::steady_clock::now();
        status = ioctl(descriptor, DRM_IOCTL_MODE_ATOMIC, request);
        const int saved_errno = errno;
        commit_test.times.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
        errno = saved_errno;
        return status;
    }

    inline int ReadCommand(const char *command, std::string &output)
    {
        int status = 0;
        output.clear();
        FILE *pipe = popen(command, "r");
        if (!pipe) return -errno;
        char buffer[128];
        while (fgets(buffer, sizeof(buffer), pipe)) output += buffer;
        if (pclose(pipe)) return -EIO;
        while (!output.empty() && (output.back() == '\n' || output.back() == '\r' || output.back() == ' ')) output.pop_back();
        return status;
    }

    class RotationSettings
    {
        std::string accelerometer_;
        std::string rotation_;
        std::string fixed_;
        bool changed_ = false;

    public:
        int Enable()
        {
            int status = 0;
            status = ReadCommand("settings get system accelerometer_rotation", accelerometer_);
            if (status) return status;
            status = ReadCommand("settings get system user_rotation", rotation_);
            if (status) return status;
            status = ReadCommand("wm fixed-to-user-rotation", fixed_);
            if (status) return status;
            if (accelerometer_ != "0" && accelerometer_ != "1" && accelerometer_ != "null") return -EINVAL;
            if (rotation_ != "null" && (rotation_.size() != 1 || rotation_[0] < '0' || rotation_[0] > '3')) return -EINVAL;
            if (fixed_ != "enabled" && fixed_ != "disabled" && fixed_ != "default") return -EINVAL;
            std::printf("DRM_TEST_SAVED accelerometer=%s rotation=%s fixed=%s\n", accelerometer_.c_str(), rotation_.c_str(), fixed_.c_str());
            changed_ = true;
            if (std::system("wm fixed-to-user-rotation enabled")) return -EIO;
            return status;
        }

        int Restore()
        {
            int status = 0;
            if (!changed_) return status;
            if (std::system(("wm fixed-to-user-rotation " + fixed_).c_str())) status = -EIO;
            const std::string command = accelerometer_ == "0" ? "wm user-rotation lock " + (rotation_ == "null" ? "0" : rotation_) : "wm user-rotation free";
            if (std::system(command.c_str())) status = -EIO;
            for (const auto &entry : {std::pair{"accelerometer_rotation", accelerometer_}, std::pair{"user_rotation", rotation_}})
            {
                const std::string restore = entry.second == "null" ? std::string("settings delete system ") + entry.first : std::string("settings put system ") + entry.first + " " + entry.second;
                if (std::system(restore.c_str())) status = -EIO;
            }
            std::string observed;
            if (ReadCommand("settings get system accelerometer_rotation", observed) || observed != accelerometer_) status = -EIO;
            if (ReadCommand("settings get system user_rotation", observed) || observed != rotation_) status = -EIO;
            if (ReadCommand("wm fixed-to-user-rotation", observed) || observed != fixed_) status = -EIO;
            changed_ = false;
            std::printf("DRM_TEST_RESTORED status=%d accelerometer=%s rotation=%s fixed=%s\n", status, accelerometer_.c_str(), rotation_.c_str(), fixed_.c_str());
            return status;
        }

        ~RotationSettings()
        {
            Restore();
        }
    };

    inline int SetRotation(char rotation)
    {
        int status = 0;
        char command[64];
        std::snprintf(command, sizeof(command), "wm user-rotation lock %c", rotation);
        status = std::system(command);
        std::printf("DRM_TEST_ROTATE target=%c command_status=%d\n", rotation, status);
        if (status) return -EIO;
        if (commit_test.inject_rotation_busy) commit_test.rotation_busy_pending.store(true);
        return status;
    }

    inline void Setup()
    {
        ImGui::GetIO().IniFilename = nullptr;
        if (font_setup) font_setup();
        else
        {
            ImFontConfig config;
            config.SizePixels = 28;
            ImGui::GetIO().Fonts->AddFontDefault(&config);
        }
    }

    inline bool Draw(float width, float height)
    {
        const float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - progress.started).count();
        auto *draw = ImGui::GetBackgroundDrawList();
        const ImU32 colors[] = {IM_COL32(242, 96, 96, 240), IM_COL32(73, 216, 151, 240), IM_COL32(79, 176, 244, 240), IM_COL32(244, 213, 86, 240)};
        const ImVec2 corners[] = {ImVec2(22, 22), ImVec2(width - 82, 22), ImVec2(width - 82, height - 82), ImVec2(22, height - 82)};
        for (size_t index = 0; index < std::size(corners); ++index)
        {
            const auto position = corners[index];
            draw->AddRectFilled(position, ImVec2(position.x + 60, position.y + 60), colors[index]);
            char label[2]{static_cast<char>('1' + index), 0};
            draw->AddText(ImVec2(position.x + 20, position.y + 12), IM_COL32(20, 24, 28, 255), label);
        }
        draw->AddLine(ImVec2(width / 2, 90), ImVec2(width / 2, height - 90), IM_COL32(255, 255, 255, 100), 2);
        draw->AddLine(ImVec2(90, height / 2), ImVec2(width - 90, height / 2), IM_COL32(255, 255, 255, 100), 2);
        const float position = std::fmod(seconds * 240.0f, std::max(1.0f, width - 200));
        draw->AddRectFilled(ImVec2(60 + position, height - 150), ImVec2(140 + position, height - 115), colors[1]);
        ImGui::SetNextWindowPos(ImVec2(105, 100), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(std::min(width - 210, 760.0f), 240), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.87f);
        ImGui::Begin("DRM Automation", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs);
        ImGui::TextUnformatted("DRM AUTOMATION");
        ImGui::Text("%.*s | round %d / %d", static_cast<int>(progress.mode.size()), progress.mode.data(), progress.round + 1, progress.rounds);
        ImGui::Text("Direction %d deg | target %d deg", progress.geometry.orientation * 90, progress.target_orientation < 0 ? progress.geometry.orientation * 90 : progress.target_orientation * 90);
        ImGui::Text("%u x %u | completed %.1f FPS", progress.geometry.width, progress.geometry.height, progress.fps);
        ImGui::Text("Frames %llu | step %zu / %zu", static_cast<unsigned long long>(progress.completed), progress.step + 1, progress.steps);
        ImGui::End();
        ++progress.drawn;
        return false;
    }

    struct SessionScope
    {
        SessionScope()
        {
            gDrmAtomicTestCommit = TestAtomicCommit;
        }
        ~SessionScope()
        {
            gDrmAtomicTestCommit = nullptr;
        }
    };

    inline int Run(std::string_view mode, int seconds, int rounds, std::string_view rotations, void (*setup_font)())
    {
        int status = 0;
        const bool rapid = mode == "rotate-fast";
        const bool rotating = mode == "rotate" || mode == "rotate-busy" || rapid;
        if ((!rotating && mode != "run" && mode != "busy") || seconds < 1 || seconds > 120 || rounds < 1 || rounds > 12) return -EINVAL;
        if (rotating && (rotations.empty() || rotations.size() > 64 || rotations.find_first_not_of("0123") != std::string_view::npos)) return -EINVAL;
        if (gDrmAtomicTestCommit || gTouchInput || ImGui::GetCurrentContext()) return -EBUSY;
        SessionScope session;
        font_setup = setup_font;
        progress.mode = mode;
        progress.rounds = rounds;
        progress.steps = rotating ? rotations.size() : 1;
        std::printf("DRM_TEST_BEGIN mode=%.*s pid=%d seconds=%d rounds=%d\n", static_cast<int>(mode.size()), mode.data(), getpid(), seconds, rounds);
        for (int round = 0; round < rounds; ++round)
        {
            progress.drawn = progress.completed = 0;
            progress.fps = 0;
            progress.round = round;
            progress.step = 0;
            progress.target_orientation = rotating ? rotations[0] - '0' : -1;
            commit_test.inject_busy = mode == "busy" || mode == "rotate-busy";
            commit_test.inject_rotation_busy = mode == "rotate-busy";
            commit_test.rotation_busy_pending.store(false);
            commit_test.busy_injections = commit_test.calls = commit_test.blocking = 0;
            commit_test.times.clear();
            commit_test.times.reserve(20000);
            commit_test.mode = {};
            commit_test.mode_query = {};
            status = rotating ? SetRotation(rotations[0]) : 0;
            if (status) return status;
            struct InputScope
            {
                ~InputScope()
                {
                    gTouchInput.reset();
                }
            } input_scope;
            gTouchInput = std::make_unique<TouchInput>();
            VulkanImGuiRenderer renderer;
            status = renderer.Init(Setup);
            progress.geometry = renderer.GetDisplayInfo();
            std::printf("DRM_TEST_INIT round=%d status=%d\n", round, status);
            progress.started = std::chrono::steady_clock::now();
            const auto expected_extent = progress.geometry.GetExtent();
            DisplayGeometry reported_geometry{};
            size_t rotation_index = 0;
            auto rotation_started = progress.started;
            auto rotation_seen = progress.started;
            bool rotation_observed = false;
            uint64_t rotation_frames = 0;
            std::future<int> rotation_command;
            uint64_t loops = 0;
            int64_t max_draw_us = 0;
            uint64_t completion_batches = 0;
            uint64_t max_batch = 0;
            VulkanDrmBackend::SubmissionTiming total_timing;
            std::vector<int64_t> completion_gaps;
            completion_gaps.reserve(20000);
            auto last_completion = progress.started;
            while (!status && (rotating ? rotation_index < rotations.size() : std::chrono::steady_clock::now() - progress.started < std::chrono::seconds(seconds)))
            {
                const auto started = std::chrono::steady_clock::now();
                status = renderer.DrawFrame(Draw);
                const auto now = std::chrono::steady_clock::now();
                max_draw_us = std::max<int64_t>(max_draw_us, std::chrono::duration_cast<std::chrono::microseconds>(now - started).count());
                ++loops;
                const uint64_t frames = renderer.GetPresentedFrames();
                if (frames > progress.completed)
                {
                    if (completion_batches) completion_gaps.push_back(std::chrono::duration_cast<std::chrono::microseconds>(now - last_completion).count());
                    last_completion = now;
                    ++completion_batches;
                    max_batch = std::max(max_batch, frames - progress.completed);
                    const auto timing = renderer.GetSubmissionTiming();
                    total_timing.record_us += timing.record_us;
                    total_timing.submit_us += timing.submit_us;
                    total_timing.present_us += timing.present_us;
                    total_timing.completion_us += timing.completion_us;
                }
                progress.completed = frames;
                progress.fps = frames / std::max(0.001, std::chrono::duration<double>(now - progress.started).count());
                const auto geometry = renderer.GetDisplayInfo();
                progress.geometry = geometry;
                if (geometry.width != reported_geometry.width || geometry.height != reported_geometry.height || geometry.orientation != reported_geometry.orientation)
                {
                    std::printf("DRM_TEST_GEOMETRY orientation=%d width=%u height=%u frames=%llu\n", geometry.orientation, geometry.width, geometry.height, static_cast<unsigned long long>(frames));
                    reported_geometry = geometry;
                }
                bool command_ready = !rotation_command.valid();
                if (!command_ready && rotation_command.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                {
                    const int command_status = rotation_command.get();
                    if (!status) status = command_status;
                    command_ready = true;
                }
                if (status || !command_ready || !rotating) continue;
                if (rapid && rotation_index + 1 < rotations.size())
                {
                    if (now - rotation_started >= std::chrono::milliseconds(120))
                    {
                        ++rotation_index;
                        rotation_started = now;
                        rotation_command = std::async(std::launch::async, SetRotation, rotations[rotation_index]);
                    }
                }
                else
                {
                    const int target = rotations[rotation_index] - '0';
                    const bool matches = geometry.orientation == target && geometry.GetExtent() == expected_extent;
                    if (rotation_observed && !matches)
                    {
                        rotation_observed = false;
                        std::printf("DRM_TEST_ROTATION_SETTLING step=%zu target=%d actual=%d\n", rotation_index, target, geometry.orientation);
                    }
                    if (!rotation_observed && matches)
                    {
                        rotation_observed = true;
                        rotation_seen = now;
                        rotation_frames = frames;
                        std::printf("DRM_TEST_ROTATION_SEEN step=%zu target=%d latency_ms=%lld width=%u height=%u\n", rotation_index, target, static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(now - rotation_started).count()), geometry.width, geometry.height);
                    }
                    if (!rotation_observed && now - rotation_started > std::chrono::seconds(3))
                    {
                        status = -ETIMEDOUT;
                        std::printf("DRM_TEST_ROTATION_FAIL step=%zu target=%d actual=%d\n", rotation_index, target, geometry.orientation);
                    }
                    if (rotation_observed && now - rotation_seen >= std::chrono::seconds(seconds))
                    {
                        const double held = std::chrono::duration<double>(now - rotation_seen).count();
                        const uint64_t completed = frames - rotation_frames;
                        std::printf("DRM_TEST_ROTATION_RESULT round=%d step=%zu target=%d frames=%llu seconds=%.6f fps=%.3f status=%d\n", round, rotation_index, target, static_cast<unsigned long long>(completed), held, completed / held, completed >= 12 ? 0 : -ETIMEDOUT);
                        if (completed < 12) status = -ETIMEDOUT;
                        ++rotation_index;
                        if (!status && rotation_index < rotations.size())
                        {
                            rotation_observed = false;
                            rotation_started = now;
                            rotation_command = std::async(std::launch::async, SetRotation, rotations[rotation_index]);
                        }
                    }
                }
                progress.step = std::min(rotation_index, progress.steps - 1);
                progress.target_orientation = rotations[progress.step] - '0';
            }
            const uint64_t frames = renderer.GetPresentedFrames();
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - progress.started).count();
            if (rotation_command.valid())
            {
                const int command_status = rotation_command.get();
                if (!status) status = command_status;
            }
            const int detached = renderer.Shutdown();
            gTouchInput.reset();
            if (commit_test.inject_busy)
            {
                std::printf("DRM_TEST_INJECTED_BUSY count=%llu blocking_atomics=%llu\n", static_cast<unsigned long long>(commit_test.busy_injections), static_cast<unsigned long long>(commit_test.blocking));
                if (!status && (commit_test.blocking != 1 || !commit_test.busy_injections)) status = -EPROTO;
            }
            std::sort(commit_test.times.begin(), commit_test.times.end());
            int64_t total_atomic_us = 0;
            for (const auto duration : commit_test.times) total_atomic_us += duration;
            if (!commit_test.times.empty()) std::printf("DRM_TEST_ATOMIC calls=%llu mean_us=%.1f p50_us=%lld p95_us=%lld max_us=%lld\n", static_cast<unsigned long long>(commit_test.calls), static_cast<double>(total_atomic_us) / commit_test.times.size(), static_cast<long long>(commit_test.times[commit_test.times.size() / 2]), static_cast<long long>(commit_test.times[commit_test.times.size() * 95 / 100]), static_cast<long long>(commit_test.times.back()));
            if (!completion_gaps.empty())
            {
                std::sort(completion_gaps.begin(), completion_gaps.end());
                // 此处记录用户态观察到的回收批次间隔，不冒充面板实际扫描间隔。
                std::printf("DRM_TEST_PACING batches=%llu max_batch=%llu gap_p50_us=%lld gap_p95_us=%lld gap_p99_us=%lld gap_max_us=%lld record_mean_us=%.1f submit_mean_us=%.1f present_mean_us=%.1f completion_mean_us=%.1f\n", static_cast<unsigned long long>(completion_batches), static_cast<unsigned long long>(max_batch), static_cast<long long>(completion_gaps[completion_gaps.size() / 2]), static_cast<long long>(completion_gaps[completion_gaps.size() * 95 / 100]), static_cast<long long>(completion_gaps[completion_gaps.size() * 99 / 100]), static_cast<long long>(completion_gaps.back()), static_cast<double>(total_timing.record_us) / completion_batches, static_cast<double>(total_timing.submit_us) / completion_batches, static_cast<double>(total_timing.present_us) / completion_batches, static_cast<double>(total_timing.completion_us) / completion_batches);
            }
            std::printf("DRM_TEST_RESULT round=%d frames=%llu seconds=%.6f fps=%.3f drawn=%llu loops=%llu max_draw_us=%lld status=%d detach=%d\n", round, static_cast<unsigned long long>(frames), elapsed, frames / std::max(0.001, elapsed), static_cast<unsigned long long>(progress.drawn), static_cast<unsigned long long>(loops), static_cast<long long>(max_draw_us), status, detached);
            if (status) return status;
            if (detached) return detached;
            if (!frames || (rotating && rotation_index != rotations.size())) return -ETIMEDOUT;
        }
        return status;
    }

    struct Scenario
    {
        std::string_view name;
        std::string_view mode;
        int seconds;
        int rounds;
        std::string_view rotations;
    };

    inline constexpr Scenario Scenarios[] = {
        {"run", "run", 10, 3, {}}, {"rotate-four", "rotate", 2, 1, "01230"}, {"rotate", "rotate", 2, 3, RotationMatrix}, {"rotate-fast", "rotate-fast", 2, 6, RapidRotations}, {"startup", "startup", 3, 2, "0123"}, {"busy", "busy", 5, 2, {}}, {"rotate-busy", "rotate-busy", 2, 2, RotationMatrix}, {"lifecycle", "run", 5, 12, {}},
    };

    struct Options
    {
        const Scenario *scenario = nullptr;
        int seconds = 0;
        int rounds = 0;
        std::string_view rotations;
    };

    inline void PrintUsage(const char *program)
    {
        std::printf("Usage: %s --drm-test [all|scenario [seconds [rounds [rotations]]]]\n", program);
        std::printf("Scenarios: run, rotate-four, rotate, rotate-fast, startup, busy, rotate-busy, lifecycle\n");
        std::printf("Seconds: 1..120; rounds: 1..12; rotations: 1..64 digits from 0..3. No arguments or all runs the full suite.\n");
    }

    inline int ParseArguments(int argc, char **argv, Options &options)
    {
        int status = 0;
        options = {};
        if (argc < 2 || argc > 6) return -EINVAL;
        if (argc == 2) return status;
        const std::string_view name = argv[2];
        if (name == "all") return argc == 3 ? 0 : -EINVAL;
        for (const auto &scenario : Scenarios)
        {
            if (scenario.name != name) continue;
            options.scenario = &scenario;
            break;
        }
        if (!options.scenario) return -EINVAL;
        options.seconds = options.scenario->seconds;
        options.rounds = options.scenario->rounds;
        options.rotations = options.scenario->rotations;
        for (int argument = 3; argument < std::min(argc, 5); ++argument)
        {
            const std::string_view value = argv[argument];
            int count = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), count);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || count < 1 || count > (argument == 3 ? 120 : 12)) return -EINVAL;
            if (argument == 3) options.seconds = count;
            else options.rounds = count;
        }
        if (argc == 6)
        {
            if (options.scenario->rotations.empty()) return -EINVAL;
            options.rotations = argv[5];
            if (options.rotations.empty() || options.rotations.size() > 64 || options.rotations.find_first_not_of("0123") != std::string_view::npos) return -EINVAL;
        }
        return status;
    }

    inline int Execute(const Options &options, void (*setup_font)() = nullptr)
    {
        int status = 0;
        RotationSettings settings;
        status = !options.scenario || !options.rotations.empty() ? settings.Enable() : 0;
        if (status) return status;
        int first_error = 0;
        int failed = 0;
        const size_t count = options.scenario ? 1 : std::size(Scenarios);
        for (size_t index = 0; index < count; ++index)
        {
            const auto &scenario = options.scenario ? *options.scenario : Scenarios[index];
            const size_t test = &scenario - Scenarios + 1;
            std::printf("DRM_SUITE_CASE_BEGIN case=%zu name=%.*s\n", test, static_cast<int>(scenario.name.size()), scenario.name.data());
            const int seconds = options.scenario ? options.seconds : scenario.seconds;
            const int rounds = options.scenario ? options.rounds : scenario.rounds;
            const auto rotations = options.scenario ? options.rotations : scenario.rotations;
            if (scenario.mode == "startup")
            {
                status = 0;
                for (const char direction : rotations)
                {
                    const int direction_status = Run("rotate", seconds, rounds, std::string_view(&direction, 1), setup_font);
                    if (!status) status = direction_status;
                }
            }
            else status = Run(scenario.mode, seconds, rounds, rotations, setup_font);
            std::printf("DRM_SUITE_CASE_RESULT case=%zu status=%d\n", test, status);
            if (status)
            {
                ++failed;
                if (!first_error) first_error = status;
            }
        }
        const int restored = settings.Restore();
        status = first_error ? first_error : restored;
        std::printf("DRM_SUITE_RESULT cases=%zu failed=%d restore=%d status=%d\n", count, failed, restored, status);
        return status;
    }
} // namespace DrmAutomation