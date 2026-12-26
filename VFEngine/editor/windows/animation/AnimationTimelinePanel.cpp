#include "AnimationTimelinePanel.hpp"
#include "AnimationEventWriter.hpp"
#include "events/EventDispatcher.hpp"
#include "events/animation/AnimationPreviewEvents.hpp"
#include "imgui.h"
#include "ImSequencer.h"
#include <glm/glm.hpp>
#include <algorithm>
#include <cstring>

namespace windows::animation
{
    class AnimationTimelinePanel::AnimationSequence : public ImSequencer::SequenceInterface
    {
    private:
        const resource::AnimationData* animData = nullptr;
        std::vector<int> channelStarts;
        std::vector<int> channelEnds;

    public:
        void setAnimationData(const resource::AnimationData* data)
        {
            animData = data;
            channelStarts.clear();
            channelEnds.clear();

            if (!data) return;

            for (const auto& channel : data->channels)
            {
                float maxTime = 0.0f;

                for (const auto& key : channel.positionKeys)
                {
                    maxTime = std::max(maxTime, key.time);
                }
                for (const auto& key : channel.rotationKeys)
                {
                    maxTime = std::max(maxTime, key.time);
                }
                for (const auto& key : channel.scalingKeys)
                {
                    maxTime = std::max(maxTime, key.time);
                }

                channelStarts.push_back(0);
                channelEnds.push_back(static_cast<int>(maxTime));
            }
        }

        int GetFrameMin() const override { return 0; }

        int GetFrameMax() const override
        {
            return animData ? static_cast<int>(animData->duration) : 0;
        }

        int GetItemCount() const override
        {
            return animData ? static_cast<int>(animData->channels.size()) : 0;
        }

        const char* GetItemLabel(int index) const override
        {
            if (!animData || index < 0 || index >= static_cast<int>(animData->channels.size()))
                return "";
            return animData->channels[index].boneName.c_str();
        }

        void Get(int index, int** start, int** end, int* type, unsigned int* color) override
        {
            if (!animData || index < 0 || index >= static_cast<int>(channelStarts.size()))
                return;

            if (start) *start = &channelStarts[index];
            if (end) *end = &channelEnds[index];
            if (type) *type = 0;
            if (color) *color = 0xFF8080AA;
        }
    };

    AnimationTimelinePanel::AnimationTimelinePanel()
        : sequenceAdapter(std::make_unique<AnimationSequence>())
    {
    }

    AnimationTimelinePanel::~AnimationTimelinePanel() = default;

    void AnimationTimelinePanel::setAnimationData(const resource::AnimationData* data)
    {
        sequenceAdapter->setAnimationData(data);
    }

    void AnimationTimelinePanel::draw(const TimelineDrawContext& ctx)
    {
        ImGui::Text("Timeline");
        ImGui::Separator();

        if (!ctx.animationData)
        {
            ImGui::TextDisabled("No animation loaded");
            return;
        }

        int sequenceOptions = ImSequencer::SEQUENCER_CHANGE_FRAME;

        if (ImSequencer::Sequencer(sequenceAdapter.get(), &ctx.currentFrame, &ctx.sequencerExpanded,
                                   &ctx.selectedChannel, &ctx.firstFrame, sequenceOptions))
        {
            seekToTime(frameToTime(ctx.currentFrame), ctx.animationData, ctx.instanceId);
        }

        if (!ctx.events.empty())
        {
            drawEventMarkers(ctx.events, ctx.animationData->duration, ctx.firstFrame);
        }

        ImGui::Spacing();
        drawEventEditor(ctx.events, ctx.savedEvents, ctx.animationPath);
    }

    void AnimationTimelinePanel::drawEventMarkers(const std::vector<animator::AnimationEvent>& events,
                                                    float duration, int firstFrame)
    {
        if (duration <= 0.0f) return;

        ImVec2 seqMin = ImGui::GetItemRectMin();
        ImVec2 seqMax = ImGui::GetItemRectMax();
        float seqWidth = seqMax.x - seqMin.x;

        if (seqWidth <= 0.0f) return;

        ImDrawList* drawList = ImGui::GetWindowDrawList();
        ImU32 eventColor = IM_COL32(255, 165, 0, 255);
        ImU32 eventSelectedColor = IM_COL32(255, 255, 0, 255);

        int frameMax = static_cast<int>(duration);

        for (int i = 0; i < static_cast<int>(events.size()); ++i)
        {
            const auto& event = events[i];
            float eventFrame = event.normalizedTime * duration;
            float relativeFrame = eventFrame - static_cast<float>(firstFrame);
            float normalizedX = relativeFrame / static_cast<float>(std::max(1, frameMax - firstFrame));

            if (normalizedX < 0.0f || normalizedX > 1.0f) continue;

            float x = seqMin.x + normalizedX * seqWidth;
            float y = seqMin.y;

            ImU32 color = (i == selectedEventIndex) ? eventSelectedColor : eventColor;

            float triSize = 6.0f;
            drawList->AddTriangleFilled(
                ImVec2(x, y),
                ImVec2(x - triSize, y - triSize * 1.5f),
                ImVec2(x + triSize, y - triSize * 1.5f),
                color);

            drawList->AddLine(ImVec2(x, y), ImVec2(x, seqMax.y), color, 1.0f);
        }
    }

    void AnimationTimelinePanel::drawEventEditor(std::vector<animator::AnimationEvent>& events,
                                                   std::vector<animator::AnimationEvent>& savedEvents,
                                                   const std::string& animationPath)
    {
        if (ImGui::CollapsingHeader("Animation Events"))
        {
            ImGui::Indent(10.0f);

            drawEventSaveButton(events, savedEvents, animationPath);
            drawEventList(events);
            drawAddEventForm(events);

            ImGui::Unindent(10.0f);
        }
    }

    void AnimationTimelinePanel::drawEventSaveButton(const std::vector<animator::AnimationEvent>& events,
                                                      std::vector<animator::AnimationEvent>& savedEvents,
                                                      const std::string& animationPath)
    {
        if (animationPath.empty()) return;

        if (eventSaveMessageTimer > 0.0f)
        {
            eventSaveMessageTimer -= ImGui::GetIO().DeltaTime;
        }

        // An empty list is saved too: that is how the last event is deleted.
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.5f, 0.15f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.2f, 0.65f, 0.2f, 1.0f));
        if (ImGui::Button("Save Events"))
        {
            eventSaveSuccess = types::AnimationEventWriter::saveEventsToAnimation(animationPath, events);
            eventSaveMessageTimer = 3.0f;
            if (eventSaveSuccess)
                savedEvents = events;
        }
        ImGui::PopStyleColor(2);

        if (eventSaveMessageTimer > 0.0f)
        {
            ImGui::SameLine();
            if (eventSaveSuccess)
                ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1.0f), "Saved!");
            else
                ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "Save failed!");
        }

        ImGui::Separator();
    }

    void AnimationTimelinePanel::drawEventList(std::vector<animator::AnimationEvent>& events)
    {
        if (events.empty())
        {
            ImGui::TextDisabled("No events defined");
            return;
        }

        ImGui::Text("Events (%zu)", events.size());
        ImGui::Separator();

        int removeIdx = -1;
        for (int i = 0; i < static_cast<int>(events.size()); ++i)
        {
            auto& event = events[i];
            ImGui::PushID(i);

            bool isSelected = (i == selectedEventIndex);
            if (ImGui::Selectable(event.name.c_str(), isSelected, ImGuiSelectableFlags_AllowDoubleClick))
            {
                selectedEventIndex = i;
            }

            if (isSelected)
            {
                ImGui::Indent(10.0f);

                char nameBuf[128];
                std::strncpy(nameBuf, event.name.c_str(), sizeof(nameBuf));
                nameBuf[sizeof(nameBuf) - 1] = '\0';
                if (ImGui::InputText("Name", nameBuf, sizeof(nameBuf)))
                {
                    event.name = nameBuf;
                }

                float time = event.normalizedTime;
                if (ImGui::SliderFloat("Time", &time, 0.0f, 1.0f, "%.3f"))
                {
                    event.normalizedTime = glm::clamp(time, 0.0f, 1.0f);
                }

                char payloadBuf[256];
                std::strncpy(payloadBuf, event.payload.c_str(), sizeof(payloadBuf));
                payloadBuf[sizeof(payloadBuf) - 1] = '\0';
                if (ImGui::InputText("Payload", payloadBuf, sizeof(payloadBuf)))
                {
                    event.payload = payloadBuf;
                }

                if (ImGui::Button("Delete"))
                {
                    removeIdx = i;
                }

                ImGui::Unindent(10.0f);
            }

            ImGui::PopID();
        }

        if (removeIdx >= 0)
        {
            events.erase(events.begin() + removeIdx);
            selectedEventIndex = -1;
        }
    }

    void AnimationTimelinePanel::drawAddEventForm(std::vector<animator::AnimationEvent>& events)
    {
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Text("Add Event");

        ImGui::InputText("Event Name", newEventName, sizeof(newEventName));
        ImGui::InputText("Payload##New", newEventPayload, sizeof(newEventPayload));

        bool canAdd = std::strlen(newEventName) > 0;
        if (!canAdd) ImGui::BeginDisabled();
        if (ImGui::Button("Add Event"))
        {
            animator::AnimationEvent newEvent;
            newEvent.name = newEventName;
            newEvent.normalizedTime = 0.5f;
            newEvent.payload = newEventPayload;
            events.push_back(newEvent);

            selectedEventIndex = static_cast<int>(events.size()) - 1;
            newEventName[0] = '\0';
            newEventPayload[0] = '\0';
        }
        if (!canAdd) ImGui::EndDisabled();
    }

    void AnimationTimelinePanel::seekToTime(float timeInTicks, const resource::AnimationData* animationData,
                                             const services::PreviewInstanceId& instanceId)
    {
        float clampedTime = glm::clamp(timeInTicks, 0.0f, animationData->duration);

        float ticksPerSec = animationData->ticksPerSecond > 0.0f ? animationData->ticksPerSecond : 24.0f;
        float timeSeconds = clampedTime / ticksPerSec;

        services::events::animpreview::SetAnimationPlaybackTimeCommand timeCmd;
        timeCmd.instanceId = instanceId;
        timeCmd.timeSeconds = timeSeconds;
        events::EventDispatcher::instance().execute(timeCmd);
    }

    int AnimationTimelinePanel::timeToFrame(float timeInTicks) const
    {
        return static_cast<int>(timeInTicks);
    }

    float AnimationTimelinePanel::frameToTime(int frame) const
    {
        return static_cast<float>(frame);
    }
}
