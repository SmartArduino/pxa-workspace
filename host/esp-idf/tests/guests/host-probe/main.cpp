// SPDX-License-Identifier: MIT
#include <pxa/app.hpp>
#include <array>
#include <cstdio>
#include <optional>

// The same signed app exercises launch, steady presentation and audio. Only a
// deliberate tap in the top-left corner requests the optional audio permission.
class HostProbe {
    std::optional<pxa::game::Renderer> renderer;
    pxa::game::DrawBuffer<512> commands;
    std::optional<pxa::Permission> permission;
    std::optional<pxa::AudioSession> audio;
    std::array<std::int16_t, 480> samples{};
    unsigned width = 0, height = 0, frames = 0;
    unsigned bytes = 0, phase = 0;
    bool alternate = false, requested = false, failed = false;

    pxa::Task<void> initialize(pxa::Context& context) {
        auto display = co_await context.window().snapshot();
        if (!display) co_return std::unexpected(display.error());
        pxa::game::RenderOptions options;
        options.width = width = display->pixel_width;
        options.height = height = display->pixel_height;
        options.direct_scanout = true;
        auto created = co_await context.game().create(options);
        if (!created) co_return std::unexpected(created.error());
        renderer.emplace(std::move(*created));
        co_return pxa::Result<void>{};
    }

    pxa::Task<void> start_audio(pxa::Context& context) {
        auto grant = co_await context.permissions().acquire("audio.playback", "media");
        if (!grant) co_return std::unexpected(grant.error());
        permission.emplace(std::move(*grant));
        auto session = co_await context.audio().open_pcm(*permission, 24000, 1, true);
        if (!session) co_return std::unexpected(session.error());
        auto committed = co_await session->graph(0);
        if (!committed) co_return std::unexpected(committed.error());
        audio.emplace(std::move(*session));
        // A quiet 200 Hz triangle. Keep phase continuous across partial writes.
        for (unsigned i = 0; i < samples.size(); ++i) {
            int p = int(i % 120);
            samples[i] = (p < 60 ? p - 30 : 90 - p) * 2;
        }
        (void)context.log().write(pxa::LogLevel::info, "HOST_PROBE audio ready");
        co_return pxa::Result<void>{};
    }

public:
    pxa::Result<void> on_start(pxa::Context& context, std::span<const std::byte>) {
        return context.tasks().start(initialize(context));
    }

    void on_pointer(pxa::Context& context, const pxa::input::Pointer& event) {
        if (event.action() != pxa::input::PointerPhase::down) return;
        alternate = !alternate;
        if (event.x >= 0 && event.y >= 0 && event.x < 40 && event.y < 40 && !requested) {
            requested = true;
            auto started = context.tasks().start(start_audio(context));
            if (!started) on_error(context, started.error());
        }
    }

    void on_frame(pxa::Context& context, pxa::game::FrameTick) {
        if (!renderer || failed) return;
        if (audio) {
            for (unsigned i = 0; i < 6; ++i) {
                auto block = std::as_bytes(std::span(samples)).subspan(phase);
                auto written = audio->write_pcm(block);
                if (!written) {
                    if (written.error() != pxa::Error::would_block) on_error(context, written.error());
                    break;
                }
                if (!*written) break;
                phase = (phase + *written) % sizeof(samples);
                bytes += *written;
            }
        }
        auto frame = renderer->frame(commands);
        frame.clear({0x0841});
        auto rect = [&](int x, int y, int w, int h, std::uint16_t color) {
            auto l = std::int16_t(x * 16), r = std::int16_t((x + w) * 16);
            auto t = std::int16_t(y * 16), b = std::int16_t((y + h) * 16);
            frame.quad({l, t, r, t, r, b, l, b}, {color});
        };
        rect(0, 0, 40, 40, audio ? 0x07e0 : 0x4208);
        rect(width / 4, height / 4, width / 2, height / 2, alternate ? 0xffe0 : 0x07ff);
        rect(frames % (width - 8), height - 12, 8, 8, 0xffff);
        auto submitted = frame.submit();
        if (!submitted) {
            if (submitted.error() != pxa::Error::would_block) on_error(context, submitted.error());
            return;
        }
        if (frames++ % 150 == 0) {
            char text[96];
            std::snprintf(text, sizeof text, "HOST_PROBE frames=%u pcm_bytes=%u", frames, bytes);
            (void)context.log().write(pxa::LogLevel::info, text);
        }
    }

    void on_error(pxa::Context& context, pxa::Error error) {
        failed = true;
        char text[64];
        std::snprintf(text, sizeof text, "HOST_PROBE error=%d", int(error));
        (void)context.log().write(pxa::LogLevel::error, text);
    }
};
PXA_APPLICATION(HostProbe)
