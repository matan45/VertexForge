#pragma once

#include <vfx/VFXCurveTypes.hpp>
#include <vfx/VFXSequenceTypes.hpp>
#include <vfx/VFXTypes.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

// VK-1779: when the VFX Sequence editor's composited preview must be rebuilt. Header-only and free of
// ImGui so the Tests project pins it (test_vfx_sequence_preview_signature.cpp).
namespace windows::vfxsequence
{
    // 64-bit FNV-1a over the values fed to it, with explicit lengths so adjacent strings cannot alias.
    class PreviewSignatureHasher
    {
    public:
        void bytes(const void* data, std::size_t size)
        {
            const auto* p = static_cast<const unsigned char*>(data);
            for (std::size_t i = 0; i < size; ++i)
            {
                value ^= p[i];
                value *= 1099511628211ull;
            }
        }
        void u64(uint64_t v) { bytes(&v, sizeof(v)); }
        void u32(uint32_t v) { bytes(&v, sizeof(v)); }
        void i32(int32_t v) { bytes(&v, sizeof(v)); }
        void u8(uint8_t v) { bytes(&v, sizeof(v)); }
        void f32(float v) { u32(std::bit_cast<uint32_t>(v)); }
        void vec2(const glm::vec2& v) { f32(v.x); f32(v.y); }
        void vec3(const glm::vec3& v) { f32(v.x); f32(v.y); f32(v.z); }
        void vec4(const glm::vec4& v) { f32(v.x); f32(v.y); f32(v.z); f32(v.w); }

        // The held alternative and its exact contents (VFXCurve / VFXGradient have no operator==).
        void propertyValue(const vfx::VFXPropertyValue& value)
        {
            u64(static_cast<uint64_t>(value.index()));
            std::visit([this](const auto& v)
            {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, float>) f32(v);
                else if constexpr (std::is_same_v<T, glm::vec2>) vec2(v);
                else if constexpr (std::is_same_v<T, glm::vec3>) vec3(v);
                else if constexpr (std::is_same_v<T, glm::vec4>) vec4(v);
                else if constexpr (std::is_same_v<T, int32_t>) i32(v);
                else if constexpr (std::is_same_v<T, bool>) u8(v ? 1u : 0u);
                else if constexpr (std::is_same_v<T, std::string>) str(v);
                else if constexpr (std::is_same_v<T, vfx::VFXCurve>)
                {
                    u64(static_cast<uint64_t>(v.keys.size()));
                    for (const vfx::VFXCurveKey& key : v.keys)
                    {
                        f32(key.time);
                        f32(key.value);
                        f32(key.inTangent);
                        f32(key.outTangent);
                    }
                }
                else if constexpr (std::is_same_v<T, vfx::VFXGradient>)
                {
                    u64(static_cast<uint64_t>(v.stops.size()));
                    for (const vfx::VFXGradientStop& stop : v.stops)
                    {
                        f32(stop.position);
                        vec4(stop.color);
                    }
                }
                else
                {
                    static_assert(sizeof(T) == 0, "hash every VFXPropertyValue alternative");
                }
            }, value);
        }
        void str(std::string_view s)
        {
            u64(static_cast<uint64_t>(s.size()));
            bytes(s.data(), s.size());
        }
        [[nodiscard]] uint64_t result() const { return value; }

    private:
        uint64_t value = 14695981039346656037ull;
    };

    // Everything VFXSequenceEditorWindow::buildSequenceDesc() turns into the composited preview, and
    // nothing else: the seed and rate the preview runs with, the asset's fixedStep and markers (time
    // and cue), and per step the fields it reads directly (kind, trigger, the .vfVFX, overrides,
    // local position / euler / scale (composeStepLocal), startTime, duration, loop, stopMode, cue)
    // plus those VFXComboTimeline::resolvePlays reads (probability, variantGroup). Labels, sockets,
    // Sound / ScriptCue payloads, step-output event wiring, bounds, prewarm and stableLoop do not
    // feed it, so editing them does not rebuild the preview. The .vfVFX files themselves are
    // covered by the window's Reload (it drops its cache and rebuilds).
    [[nodiscard]] inline uint64_t sequencePreviewSignature(const vfx::VFXSequenceData& data,
                                                           uint32_t previewSeed, float previewRate)
    {
        PreviewSignatureHasher h;
        h.u32(previewSeed);
        h.u32(data.seed);
        h.f32(previewRate);
        h.f32(data.fixedStep);

        h.u64(static_cast<uint64_t>(data.eventMarkers.size()));
        for (const vfx::VFXSequenceEventMarker& marker : data.eventMarkers)
        {
            h.f32(marker.time);
            h.str(marker.cueName);
        }

        h.u64(static_cast<uint64_t>(data.steps.size()));
        for (const vfx::VFXSequenceStep& step : data.steps)
        {
            h.u8(static_cast<uint8_t>(step.kind));
            h.u8(static_cast<uint8_t>(step.trigger));
            h.str(step.vfxRef.isValid() ? step.vfxRef.toHexString() : std::string());
            h.vec3(step.localPosition);
            h.vec3(step.localEulerDeg);
            h.vec3(step.localScale);
            h.f32(step.startTime);
            h.f32(step.duration);
            h.u8(step.loop ? 1u : 0u);
            h.u8(static_cast<uint8_t>(step.stopMode));
            h.str(step.cueName);
            h.f32(step.probability);
            h.i32(step.variantGroup);

            h.u64(static_cast<uint64_t>(step.overrides.size()));
            for (const vfx::VFXParamOverride& paramOverride : step.overrides)
            {
                h.str(paramOverride.name);
                h.propertyValue(paramOverride.value);
            }
        }
        return h.result();
    }
}
