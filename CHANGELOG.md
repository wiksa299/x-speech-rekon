# X-Speech Listen changelog

## Unreleased

- Show the decoder head in Model details for every model, with the label in English, French and Spanish.
- Show the decoding mode and start time in Activity, identify failed operations in Diagnostics, and refine the settings columns and scrolling.
- Offer adjustable lexical bias during streaming decoding with Nemotron 3.5 and both GigaAM models. Add per-model chunk durations and an optional preference for English in GigaAM v4.
- Add Parakeet Ultra, GigaAM Multilingual v2 and Granite Speech 5.0 TurboCTC 470M in Q4_K_M, Q6_K and Q8_0. Ultra and Granite support adjustable lexical bias. GigaAM Multilingual v2 can use an explicit speech language.
- Report inaccessible model folders, and show both file sizes when only the previous Fluid Speech Pro file is installed.
- Reject empty test catalogs and verify the content of the French and Spanish reference transcriptions in the Windows package checks.
- Show recognition test status beside the card title and use the same live dBFS gauge as Microphone Check. Show the timings for the same completed request in Diagnostics. Use a neutral separator below the tabs and insets at both ends of the vertical scrollbar.
- Remove live microphone monitoring. The guided microphone check can still replay the completed recording.
- Let users click anywhere on an Activity card to toggle details, clarify the subscriber list, and show the ABI version in Diagnostics.
- Simplify the guided microphone check by keeping playback errors visible and removing redundant messages about the recorded take.
- Recover when an unload cannot enter the engine queue, and cancel clipboard work when the plugin closes.
- Show GigaAM's GPU weight estimate when driver memory readings are unavailable, and round model sizes to whole MB.
- Install verified downloads with an atomic no-replace rename where supported and check the English reference transcript when packaging Windows and macOS.
- Add Parakeet 110M and GigaAM v4 in Q4_K_M, Q6_K and Q8_0, with adjustable lexical bias and up to four ranked hypotheses.
- Offer the normal-mode CrispASR Q4_K for Fluid Speech Pro.
- Offer a CPU memory setting for Parakeet and Nemotron that keeps compatible weights in F16 and reloads the model automatically according to its load policy.
- Apply the configured CPU thread count during Parakeet audio feature extraction.
- Disable GigaAM's CPU keep-warm thread by default on Vulkan.
- Show the model's local availability after download and retain feedback for transfer failures and cancellations.
- Remove Moonshine Small Streaming. Parakeet 110M is the lightweight English option, and Nemotron 3.5 Streaming provides early decoding.
- Use upstream transcribe.cpp pointwise kernels for compact Fluid models and reduce work in the GigaAM beam decoder.
- Use grey for secondary information and confirmations, amber for warnings and recovery notices, and red for failed actions.
- Align the lexical bias and weight controls, inset scrollable tabs, and refine Activity cards and the subscribers menu.
- Round all four corners of the scrollbar track in scrollable tabs and keep an eight-unit gap between the content and the visible track.
- Treat a silent capture as a neutral result and keep it out of the incident log.
- Retry the latest microphone preparation settings if the engine queue is full. Keep the confirmed model state until unloading completes, and recover if the engine stops responding.
- Reuse Activity rendering slots and retain each request's expanded state while it remains in the history.
- Keep progressing model downloads alive and reuse unchanged Fluid model verifications across scans.
- Reapply the bundled transcribe.cpp patches whenever a patch changes and verify the content of the English reference transcription in the real-model test.
- Use macOS system fonts for Chinese, Japanese and Korean text.

- Give Microphone its own tab with the guided input check, recording playback and in-flight indicator settings.
- Align the model and engine selectors, and show setting help on the label.
- Apply the shared interface spacing and checkbox sizes across settings, and distinguish pending requests from errors in Activity.
- Use expandable activity cards with a transcript preview and separate recognition and timing details.
- Match the Activity card spacing and subscriber button to the mockup, and wrap the test summary in Diagnostics.
- Apply the CPU thread setting from the next transcription without restarting the engine or reloading a loaded model.
- Show a red **Disable engine** or green **Enable engine** action, with a separate suspend control.
- Put the lexical bias dropdown and weight controls in two equal columns below the decoding paths. Keep the reset button beside the slider and stack the settings when space is limited. Show early decoding for streaming models.
- Display resident RAM and GPU memory with the value beside its label. Keep the resource class in model descriptions and show live memory readings in Engine and Diagnostics.
- Use a native-size transcript font, align activity details to the left, and make settings checkboxes compact.
- Refresh the memory readings after model state changes and successful transcriptions.
- Show which stage timed out in Test and use the available CJK fallback fonts for transcripts.

## 0.1.0-beta.3

- Document inter-plugin status and recovery, and add compile-time checks for the published C ABI v1.
- Clean up interrupted model downloads without disrupting an active transfer.
- Limit the time spent waiting for a blocked preferences write during shutdown and retain the last complete file.
- Preserve PTT results and other acknowledgments when microphone or download telemetry accumulates.
- Space automatic engine restarts after repeated failures and keep manual restart available during the retry delay.
- Save a confirmed model selection independently of the active PTT and report the status of the latest settings write.
- Keep input enumeration and microphone test operations responsive during model loading and inference.
- Centralize helper supervision and complete pending results before handling a closed connection.
- Recover from stalled model preload and allow a manual restart during loading.
- Recover models moved in the current folder and allow reidentifying a replacement at the same path.
- Follow the system default when using a prepared microphone and preserve PCM timing across fast PTT releases.
- Avoid rehashing unchanged Fluid weights during selection and exercise the default quantizations in Windows CI.

- Fix delivery of buffered PTT results during engine shutdown and isolate queued events by subscription.
- Recover corrupt Fluid downloads without overwriting existing files and clean temporary weights after forced engine stops.
- Add opt-in microphone preparation, next-cycle PTT notification and capture timing diagnostics.
- Preserve valid preferences when another field is malformed. Report vocabulary bias only when the decoder uses prepared terms.

- Rename the plugin and Windows package to X-Speech Listen. Use the Listen signatures, datarefs and ABI v1 header for integrations.
- Package Linux x86-64 with CPU and Vulkan.
- Add a macOS arm64 build with CPU, precompiled Metal shaders and Core Audio.
- Update to transcribe.cpp 0.5.2 with GGML 1.1.0 and retain the Listen decoding and Fluid Speech changes.
- Show resident engine RAM and GPU memory in Settings and Diagnostics. Include the timings of the last recognition test in Diagnostics.

- Offer the compact Fluid Speech Pro Q8_0 conversion from CrispASR and run its residual encoder block in transcribe.cpp. Existing FluidVoice Pro files remain loadable.
- Align the settings window with X-Speech Speak. Wrap controls in narrow windows, show the active models path between the field and the buttons while editing, and support system clipboard shortcuts in the folder field.
- Show known engine failures directly in the Engine panel.
- Prefer Q6_K where available and show a description and RAM estimate for the selected model and quantization.

## 0.1.0-beta.2

- Add Fluid Speech Mini and Pro with verified model downloads and compact weights.
- Use Moonshine Small Streaming in the Moonshine slot.
- Add a lexical bias toggle, model-specific default weight and optional TDT beams of two to four paths.
- Expose ranked transcript candidates in the C event payload. The first candidate remains in the primary transcript field.

## 0.1.0-beta.1

First Windows x64 beta for X-Plane 12.4.4 or later.

- Local push-to-talk speech recognition with Parakeet v2 and v3, Moonshine Streaming, and Nemotron 3.5 Streaming. The model catalog supports downloads and local model discovery.
- CPU inference by default, with optional Vulkan and automatic CPU fallback if a compatible GPU cannot load the model.
- Native C ABI v1 for per-client vocabulary, targeted transcripts and model metadata. The optional Diagnostic plugin demonstrates integration and provides a mappable PTT command.
- Microphone setup and monitoring, audio file tests, an in-flight capture indicator, request history and copyable diagnostics.
- English, French and Spanish interfaces for both plugins. Follow the simulator language or save a manual choice. Additional translations can be supplied as JSON files.

The beta package targets Windows x64. See the [installation instructions](README.md#install-and-test).
