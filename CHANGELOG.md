# X-Speech Listen changelog

## Unreleased

- Give Microphone its own tab with the guided input check, playback, monitoring and in-flight indicator settings.
- Align the model and engine selectors, and show setting help on the label.
- Use expandable activity cards with a transcript preview and separate recognition and timing details.
- Apply the CPU thread setting from the next transcription without restarting the engine or reloading a loaded model.
- Show a green or red button for the saved engine state, with a separate suspend control.
- Use numbered decoding path buttons and place lexical bias, weight and reset on one row when space permits. Show early decoding for streaming models.
- Display resident RAM and GPU memory with the value beside its label. Keep the resource class in model descriptions and show live memory readings in Engine and Diagnostics.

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
