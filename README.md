# X‑Speech Listen

Add local push-to-talk speech recognition to your X-Plane plugin through a native C API. X‑Speech Listen is a shared speech recognition service for X‑Plane 12.4.4 or later. It runs Parakeet 110M, v2, v3 and Ultra, GigaAM v4 and Multilingual v2, Granite Speech 5.0 TurboCTC 470M, Fluid Speech Mini and Pro, and Nemotron 3.5 Streaming on the user's machine. Listen uses the CPU by default. The Windows and Linux x86-64 builds offer Vulkan on compatible GPUs. The macOS arm64 build offers Metal on Apple Silicon.

[Install](#install-and-test) · [Integrate with your plugin](#integrate-with-your-x-plane-plugin) · [Build from source](#build-and-test-without-the-simulator) · [Release notes](CHANGELOG.md)

## Install and test

In GitHub **Actions**, open a successful run for the `main` branch and download the artifact for your platform. It contains the installable ZIP and its SHA‑256 file. The **Windows and Linux x86-64** workflow builds for Windows and for Ubuntu 24.04 or compatible Linux distributions. The **macOS arm64** workflow builds for Apple Silicon with macOS 12 or later as the deployment target. The macOS CI package uses ad hoc signatures. Gatekeeper and real microphone access still need validation in X-Plane on a Mac.

1. Close X‑Plane and extract `X-Speech-Listen` into `Resources/plugins`. To reuse existing models, select their folder in Settings. Extract `X-Speech-Listen-Diagnostic` alongside Listen to try the reference client.
2. Start X‑Plane and open **Plugins → X-Speech Listen → Settings**. In **Models Folder**, enter the full path to an existing folder and click **Apply**. On Windows and macOS, you can also select the folder with **Browse…**. Select a model such as Parakeet v3. Listen preselects the recommended variant in the catalog. For most models this is **Q6_K** when available. Granite starts on **Q8_0**. **Download** appears if the selected variant is missing from the models folder. Select **Use this model** when the variant is available.
3. Open **Test**. **Recognition Test** shows **Ready** when you can start. Try **Test the built-in recording** or **Choose a WAV file…** with a recording of up to 30 seconds. Press **Hold to talk** to see the live input level in dBFS. The gauge clears when you release. Results appear under **Transcript**.
4. To test inter-plugin PTT with the diagnostic client, bind `xspeech_listen/diagnostic/ptt` in X‑Plane. Open its diagnostic window, hold the binding while speaking, and release it to see the transcript and model identity.

For English-only recognition, try **Parakeet v2** or the smaller **Parakeet 110M**. The built-in test uses English for English-only models and GigaAM v4. For the other multilingual models, it uses French or Spanish when X‑Plane uses that language and English otherwise. An explicit recognition language for GigaAM Multilingual v2 or Nemotron takes precedence. Listen saves the selection separately for each model.

| Model | Recognition languages | Quantizations | Decoding paths |
| --- | --- | --- | --- |
| Parakeet 110M | English | Q4_K_M, Q6_K, Q8_0 | 1–4 |
| Parakeet v2 | English | Q4_K_M, Q6_K, Q8_0 | 1–4 |
| Parakeet v3 | Multilingual | Q4_K_M, Q6_K, Q8_0 | 1–4 |
| Parakeet Ultra | 25 languages, automatically selected | Q4_K_M, Q6_K, Q8_0 | 1 |
| GigaAM v4 | English and Russian in Auto. Optional preference for English. | Q4_K_M, Q6_K, Q8_0 | 1–4 after release, or 1 with streaming decoding |
| GigaAM Multilingual v2 | 21 languages in Auto. Optional English, French or Spanish selection. | Q4_K_M, Q6_K, Q8_0 | 1, with optional streaming decoding |
| Granite Speech 5.0 TurboCTC 470M | 7 languages, automatically selected | Q4_K_M, Q6_K, Q8_0 | 1 result, with optional internal lexical search |
| Fluid Speech Mini | English | Mixed Q2_K/Q4_K | 1–4 |
| Fluid Speech Pro | Multilingual | Q4_K, Q8_0 | 1–4 |
| Nemotron 3.5 Streaming | Multilingual, with optional English, French or Spanish selection | Q4_K_M, Q6_K, Q8_0 | 1, with optional streaming decoding |

Model downloads are pinned in the [catalog](assets/catalog.json). See the [model notices](assets/MODEL-NOTICES.md) for sources and credits.

## Integrate with your X-Plane plugin

Include [`xspeech_listen.h`](include/xspeech_listen.h), which defines C ABI v1 and ships in the standard ZIP. Install the provider alongside your plugin and discover it by its `wiksa.x-speech-listen` signature. Your plugin owns its push-to-talk command and chooses how to interpret the transcript. The provider opens the microphone for one accepted request at a time and sends the result only to the client that started that session.

### Minimal C client

Call `EnableVoicePTT()` from `XPluginEnable` and `DisableVoicePTT()` from `XPluginDisable`. If your plugin already exports `XPluginReceiveMessage`, merge the handler below into that callback. Replace `example/voice/ptt` with your own command name and bind it in X‑Plane. Send requests from XPLM callbacks on the simulator's main thread.

```c
#include <XPLMPlugin.h>
#include <XPLMProcessing.h>
#include <XPLMUtilities.h>
#include <stdbool.h>
#include <stdio.h>
#include "xspeech_listen.h"

static XPLMPluginID voice_provider = XPLM_NO_PLUGIN_ID;
static XPLMCommandRef voice_command;
static uint64_t voice_session;
static bool voice_subscribed;
static bool voice_held;
static bool voice_listening;
static float voice_deadline;
static uint32_t voice_status = XSL_SERVICE_UNAVAILABLE;
static char voice_text[XSL_MAX_TEXT_BYTES + 1];

static void CloseVoiceSession(uint32_t status) {
    voice_session = 0;
    voice_held = false;
    voice_listening = false;
    voice_status = status;
    if (status == XSL_SERVICE_UNAVAILABLE || status == XSL_NOT_SUBSCRIBED) {
        voice_provider = XPLM_NO_PLUGIN_ID;
        voice_subscribed = false;
    }
}

static XslRequest SendVoiceRequest(uint32_t operation, uint64_t session,
                                   const XslString *terms, uint32_t count) {
    XslRequest req = {0};
    req.version = XSL_ABI_VERSION;
    req.struct_size = sizeof req;
    req.operation = operation;
    req.status = XSL_SERVICE_UNAVAILABLE;
    req.session = session;
    req.terms = terms;
    req.term_count = count;
    if (voice_provider != XPLM_NO_PLUGIN_ID && XPLMIsPluginEnabled(voice_provider))
        XPLMSendMessageToPlugin(voice_provider, XSL_MESSAGE_REQUEST, &req);
    return req;
}

static float VoiceWatchdog(float since_call, float since_loop, int counter, void *context) {
    (void)since_call;
    (void)since_loop;
    (void)counter;
    (void)context;
    if (voice_session) {
        if (XPLMFindPluginBySignature(XSL_PROVIDER_SIGNATURE) != voice_provider ||
            !XPLMIsPluginEnabled(voice_provider)) {
            CloseVoiceSession(XSL_SERVICE_UNAVAILABLE);
        } else if (XPLMGetElapsedTime() >= voice_deadline) {
            SendVoiceRequest(XSL_PTT_CANCEL, voice_session, NULL, 0);
            voice_subscribed = false;
            CloseVoiceSession(XSL_TIMEOUT);
        }
    }
    return 0.1f;
}

static int OnVoiceCommand(XPLMCommandRef command, XPLMCommandPhase phase, void *context) {
    (void)command;
    (void)context;
    if (phase == xplm_CommandBegin && !voice_session) {
        voice_text[0] = '\0';
        XPLMPluginID found = XPLMFindPluginBySignature(XSL_PROVIDER_SIGNATURE);
        if (found != voice_provider) voice_subscribed = false;
        voice_provider = found;
        if (!voice_subscribed) {
            XslRequest reply = SendVoiceRequest(XSL_SUBSCRIBE, 0, NULL, 0);
            if (reply.status != XSL_OK) {
                CloseVoiceSession(reply.status);
                return 1;
            }
            voice_subscribed = true;
            /* Re-register your vocabulary here after each subscription. */
        }
        XslRequest reply = SendVoiceRequest(XSL_PTT_BEGIN, 0, NULL, 0);
        if (reply.status == XSL_OK) {
            voice_session = reply.session;
            voice_held = true;
            voice_status = XSL_OK;
            voice_deadline = XPLMGetElapsedTime() + 33.0f;
        } else {
            CloseVoiceSession(reply.status);
        }
    } else if (phase == xplm_CommandEnd && voice_held) {
        voice_held = false;
        voice_listening = false;
        XslRequest reply = SendVoiceRequest(XSL_PTT_END, voice_session, NULL, 0);
        if (reply.status == XSL_OK)
            voice_deadline = XPLMGetElapsedTime() + 23.0f;
        else
            CloseVoiceSession(reply.status);
    }
    return 1;
}

void EnableVoicePTT(void) {
    voice_command = XPLMCreateCommand("example/voice/ptt", "Hold to talk");
    if (voice_command) XPLMRegisterCommandHandler(voice_command, OnVoiceCommand, 1, NULL);
    XPLMRegisterFlightLoopCallback(VoiceWatchdog, 0.1f, NULL);
}

void DisableVoicePTT(void) {
    XPLMUnregisterFlightLoopCallback(VoiceWatchdog, NULL);
    if (voice_command) XPLMUnregisterCommandHandler(voice_command, OnVoiceCommand, 1, NULL);
    if (voice_subscribed && XPLMFindPluginBySignature(XSL_PROVIDER_SIGNATURE) == voice_provider)
        SendVoiceRequest(XSL_UNSUBSCRIBE, 0, NULL, 0);
    voice_command = NULL;
    CloseVoiceSession(XSL_SERVICE_UNAVAILABLE);
}

PLUGIN_API void XPluginReceiveMessage(XPLMPluginID sender, int message, void *parameter) {
    if (sender != voice_provider || message != XSL_MESSAGE_EVENT || !parameter) return;
    const XslEvent *event = (const XslEvent *)parameter;
    if (event->version != XSL_ABI_VERSION || event->struct_size < XSL_EVENT_BASE_SIZE) return;
    if (event->kind == XSL_SERVICE_STOPPED) {
        CloseVoiceSession(XSL_SERVICE_UNAVAILABLE);
        return;
    }
    if (!voice_session || event->session != voice_session) return;
    if (event->kind == XSL_CAPTURE_STARTED) {
        voice_listening = voice_held;
    } else if (event->kind == XSL_RESULT) {
        if (event->status == XSL_OK && event->text)
            snprintf(voice_text, sizeof voice_text, "%s", event->text);
        CloseVoiceSession(event->status);
    }
}
```

The example uses `voice_listening` for a capture indicator and copies the transcript into `voice_text`. It watches for provider loss during a session and rediscovers the provider on the next PTT press. Its watchdog allows 33 seconds from an accepted press and refreshes the deadline to 23 seconds after an accepted release. On expiry it attempts `XSL_PTT_CANCEL` and clears the local session so the next press can proceed.

### Request status and session lifecycle

Request replies are synchronous. `XSL_GET_STATUS` works before subscription. When `status == XSL_OK`, read `service_status` for engine availability and `model_state` for the selected profile's load state. This also applies to `XSL_SUBSCRIBE`: a successful subscription can coexist with an unavailable engine. `supports_vocabulary` reflects the selected profile, decoding mode and the user's lexical bias setting. The reply includes the profile's model ID and quantization.

`XSL_PTT_BEGIN` returns a session ID on acceptance. `XSL_CAPTURE_STARTED` confirms audio while the button is held and can be absent after a quick release. `XSL_RESULT` ends the session, including after cancellation or an engine failure, while the same subscription remains reachable. Both events arrive asynchronously as `XSL_MESSAGE_EVENT`. Match the provider and session, and copy any data you need beyond the callback. `XSL_SERVICE_STOPPED` has session ID zero and ends the subscription and any open PTT on it.

Listen currently allows 2 seconds for capture to start and 30 seconds from an accepted press to release. After release it allows 10 seconds for a loaded model or 20 seconds otherwise. On expiry, `XSL_RESULT` reports `XSL_TIMEOUT` and identifies the stage. Use a separate client deadline to recover if the provider disappears or delivery is interrupted.

| Status or event | What the client should do |
| --- | --- |
| `XSL_SERVICE_UNAVAILABLE`, `XSL_NOT_SUBSCRIBED` or `XSL_SERVICE_STOPPED` event | Clear the session and discover the provider again. Resubscribe and resend vocabulary after a provider reload. The example rediscovers on the next PTT press. |
| `XSL_ENGINE_RESTARTING` | Show that recognition is temporarily unavailable and let the user retry after the engine recovers. A restart from **Settings** preserves subscriptions. |
| `XSL_ENGINE_DISABLED`, `XSL_ENGINE_SUSPENDED` | Recognition is paused from **Settings**. The subscription stays active. The user can enable or resume the engine. |
| `XSL_BUSY` | A PTT or built-in test is active. The session remains busy through transcription after release. Wait for it to finish. |
| `XSL_MODEL_UNAVAILABLE` or `XSL_MIC_UNAVAILABLE` | Ask the user to check the selected model or microphone. |
| `XSL_BAD_VERSION` | Check that the client and the installed provider use a compatible API version. |

The [diagnostic client source](src/diagnostic.cpp) shows periodic discovery and a UI that reports request status.

### Model metadata and subscriber vocabulary

A successful `XSL_RESULT` includes the raw UTF-8 transcript, `model_id`, `quantization`, `revision` and `language` if known. Use the result metadata to choose any text normalization specific to the model that handled the request. `capture_ms` is the audio duration. `compute_ms` measures time spent in decoding calls, excluding model loading and waiting for audio.

Parakeet Ultra uses `parakeet-ultra`, GigaAM Multilingual v2 uses `gigaam-multilingual-v2-e2e-rnnt`, and Granite uses `granite-speech-5.0-470m-turboctc-multilingual`. With GigaAM Multilingual v2, `language` carries the explicitly selected code when set and is empty in Auto mode.

After each subscription, send optional words or phrases with `XSL_SET_VOCABULARY`. Insert the following at the vocabulary comment in the example handler.

```c
static const XslString terms[] = {
    {"flight level", sizeof "flight level" - 1},
    {"hold short", sizeof "hold short" - 1}
};
XslRequest vocabulary = SendVoiceRequest(XSL_SET_VOCABULARY, 0, terms, 2);
if (vocabulary.status != XSL_OK) {
    CloseVoiceSession(vocabulary.status);
    voice_subscribed = false; /* Retry vocabulary registration on the next press. */
    return 1;
}
```

Check `vocabulary.status` for errors such as `XSL_VOCABULARY_LIMIT`. The provider copies the terms during the call and snapshots the requesting subscriber's list at `XSL_PTT_BEGIN`. Each new list replaces the previous one. An empty list clears it. The provider sends terms when lexical bias is enabled and the decoding mode supports it, including streaming decoding with Nemotron and GigaAM. The `vocabulary` field reports whether the model applied the terms, had no terms to apply, or does not support them.

A successful event can carry up to `XSL_MAX_CANDIDATES` ranked hypotheses. Check `event->struct_size >= sizeof(XslEvent)` before reading `candidate_count` and `candidates`. Each `XslString` supplies a UTF-8 pointer and byte length. Element zero matches `text`. Copy any data you need before returning from the XPLM callback. Your plugin is responsible for validating the text and any action it derives from it.

### ABI v1 compatibility

Set `version` to `XSL_ABI_VERSION` and `struct_size` to the size of the request you send. Use `XslRequest` for all operations. The provider reads the base request fields and accepts larger ABI v1 structures. For events, first check the version and `XSL_EVENT_BASE_SIZE`. Check the full `XslEvent` size before reading ranked hypotheses.

ABI v1 fixes the numeric message, operation, status and event codes and the size, alignment and field offsets of its C structures on supported 64-bit builds. Build without custom struct packing. The build checks these values against the v1 contract. Existing clients compiled against ABI v1 can continue using their current header and binary.

### Read-only X-Plane datarefs

| Dataref | Integer value |
| --- | --- |
| `xspeech_listen/service/ready` | `1` when the engine has confirmed its current configuration and has completed any recovery, preload or unload. |
| `xspeech_listen/model/state` | `0` unavailable, `1` unloaded, `2` loading, `3` loaded. |
| `xspeech_listen/ptt/busy` | `1` during an accepted PTT or built-in test, through its terminal result. |

The datarefs return zero while the provider is disabled. Their names are also defined in `xspeech_listen.h`.

## Settings and troubleshooting

Open the **Microphone** tab. Pick an input or follow the system default. **Microphone Check** runs a guided ten-second test using the same capture path as push-to-talk and works without a speech model. It reports the peak for the whole recording and the RMS level for detected speech, both in dBFS. It also flags a weak signal or clipping. Adjust input gain in your operating system and run the test again. **Play recording** uses the default audio output. Listen discards the recording when you leave the tab, close the window, change input or start another test.

Under **Settings → Interface Language**, choose **Follow X-Plane** (default) or select a language by name. Listen ships English, French and Spanish. The provider and Diagnostic menus and panels switch immediately, including during a PTT session. The choice is saved in X-Plane’s preferences. Recognition language and the built-in test recording keep their own selection rules.

Use **Activity** to see which plugins are subscribed and inspect the 12 most recent requests. Each card shows the local start time and, after a successful transcription, the mode used for that request. Microphone requests show **Streaming** or **After release**. WAV tests and the built-in sample show **Full recording**. Click anywhere on a request card to expand or collapse its transcript and the available **Recognition** and **Timings** details. For a microphone request, **Listening · Audio received** appears when the provider receives confirmation of the first audio block. Activity distinguishes a release before the first PCM block from a block whose confirmation arrived after release. The cards also show the model, quantization, vocabulary status and time to result after PTT release or WAV test start. Listen keeps this history in memory for the lifetime of the provider.

Open **Diagnostics → Copy diagnostics** for versions (including the public ABI), engine and model state, microphone, requested and effective compute devices, settings storage, and up to eight recent incidents. Incidents identify the failed operation. Routine restarts, cancellations, silence and PTT release before audio are tracked through the engine state or Activity. The report contains technical information only. X‑Speech Listen entries in `Log.txt` also record status codes and timings.

Listen saves confirmed changes to `x-speech-listen.json` in a separate process, even when recognition is disabled. **Settings storage** in Diagnostics shows when a save is in progress or needs a retry. If model identification finishes during a PTT, Listen saves the confirmed selection and applies it after the take. The last working model remains available for recovery. On shutdown, Listen gives the latest queued save up to 350 ms to complete before cancelling the writer. An interrupted write leaves the last complete preferences file available.

The **Engine** panel shows the helper's status, the inference engine name and any known reason for a failure. The red **Disable engine** and green **Enable engine** actions change the saved engine state across simulator sessions. **Suspend** stops it for the current plugin session. **Restart engine** restarts the helper while retaining the active profile, subscriptions and activity history. It is also available during model preload. If a preload stalls for 60 seconds, Listen restarts the helper and loads that model on the next use. The saved preload preference is kept. The reason appears in Diagnostics until you reselect the model or restart the engine. The compute selector lists CPU and detected Vulkan or Metal devices. In CPU mode, the selected number of threads applies from the next transcription without restarting the engine or reloading a loaded model.

For Parakeet 110M, Parakeet v2/v3 and Nemotron, **CPU memory** offers **Prioritize speed** (default) or **Reduce RAM usage**. The second mode keeps compatible pointwise weights in F16 and can increase transcription time. It uses the same GGUF files. After any current request finishes, the running engine unloads the model. It reloads immediately with **On engine start**, or on the next transcription with **On first use**. The saved setting also applies if a GPU falls back to CPU.

Switching compute devices reconfigures the model. The Engine panel shows **Preparing recognition…** while a running helper applies a configuration or completes a pending unload. **Restarting engine…** indicates a manual restart or automatic recovery. After repeated failures, Listen spaces automatic restarts by up to eight seconds. Ten seconds of stable service restore the initial retry delay. **Restart engine** is available during this wait.

**Engine RAM (model included)** shows the helper's physical memory use, including mapped model pages already in RAM. On Windows this is the process working set. CPU inference can bring additional mapped pages into RAM on the first transcription. The Engine and Diagnostics panels share a sample taken every two seconds while the window is open. They also refresh it after model state changes and successful transcriptions. GPU mode shows estimated dedicated VRAM or shared GPU allocations for the helper when the backend can report them. Shared GPU memory can overlap with resident RAM. When allocation data is unavailable, the panels can show the estimated size of model weights placed on that GPU, including for GigaAM. A dash indicates an unavailable reading.

**Diagnostics → Last Test Timings** shows the most recent successful test with its model, quantization and effective compute device. For a microphone test, it includes the two capture startup intervals and the total time from release to result. For a recording, it shows the total time from test start to result. Model loading includes file verification and any model preparation. Audio preparation, encoding and decoding show the engine's internal timings. The total also covers delivery to the plugin, and streaming decoding can run before release. Missing measurements appear as dashes. **Copy diagnostics** includes these readings.

The **Models** panel shows the model's load state and identifies the model in memory. The summary below the selector shows the selected model's languages, resource class, file size and local availability. Expand **Model details** to see its recognition features. The resource class comes from the peak RAM measured for the catalog file in a Linux CPU benchmark. The classes are **Very light** below 300 MiB, **Light** from 300 MiB, **Medium** from 600 MiB, and **Heavy** from 1,000 MiB. **Use this model** appears when you select a different model, quantization or file. It also lets you retry a model after a failed load, including when a replacement has the same filename. Load and unload policy changes apply automatically. With **On engine stop**, the model stays loaded until the engine stops. The **Inactivity (minutes)** slider appears with **After inactivity** and applies the selected delay when you release the slider. At startup, Listen looks for the selected model and quantization in the current folder even if the file moved. If needed, it verifies the last working selection before trying another compatible file. It can also restore the last working model after a model fails to load.

Under **Recognition**, set **Lexical bias** to **Enabled** to use the requesting plugin's vocabulary. **Weight** controls how strongly the decoder favors the terms. **Restore default** restores the model’s default weight. Select **Disabled** to disable both weight controls while keeping the saved weight. A weight of zero disables bias. On models that offer **Decoding paths**, **1** uses greedy decoding and **2–4** use beam search. A wider beam can return additional ranked hypotheses and take longer. Granite checks four prefixes internally when it can apply a vocabulary and returns one transcript.

Set **Streaming decoding** to **Enabled** to start decoding while you speak. Listen returns the final transcript after you release PTT. Streaming decoding uses one path and supports lexical bias with either GigaAM model and Nemotron. **Chunk duration** sits next to **Streaming decoding** and is available when it is enabled. GigaAM offers 160, 320 (default) or 640 ms. Nemotron offers the model default and the supported blocks reported by the loaded GGUF. The catalog models support 80, 320, 560 and 1,120 ms. Listen saves the duration separately for each model and uses the new value on the next transcription. Turning off streaming decoding restores the saved path count.

Streaming decoding can shorten the wait after release, and the transcript can differ from full-utterance recognition. For example, GigaAM Multilingual v2 Q6 omits the heading value on the bundled Spanish sample in streaming decoding mode. Full-utterance recognition returns the value on that sample.

For GigaAM v4, **Recognition language** defaults to **Auto (English and Russian)** and preserves both alphabets. **Prefer English** penalizes Cyrillic tokens during decoding and can help with English commands. The client can still send vocabulary, and Listen continues to report GigaAM v4's actual language metadata.

Listen disables GigaAM's CPU keep-warm thread by default during Vulkan encoding to reduce CPU use alongside X-Plane. For troubleshooting, launch the simulator with `TRANSCRIBE_GIGAAM_NO_KEEP_WARM=0` to enable it on GPU or `TRANSCRIBE_GIGAAM_NO_KEEP_WARM=1` to disable it on all GPU backends.

You can paste a path from the system clipboard into **Models Folder**. While the draft differs from the active folder, Listen shows the active path between the field and the buttons. The new path becomes active after **Apply** and a successful scan. If the active folder becomes inaccessible, **Rescan** reports the scan error and Listen pauses model selection and downloads from that folder. Restore access and rescan, or apply another folder. Listen can create its default models folder on the first download. Pending clipboard operations are cancelled when the plugin is disabled.

Fluid Speech Mini downloads the mixed **Q2_K/Q4_K** weights published by FluidVoice. **Fluid Speech Pro** offers the [CrispASR conversions](https://huggingface.co/cstr/fluid-speech-pro-GGUF) in **Q4_K** and **Q8_0** with the residual encoder block and normal transcription. Existing FluidVoice Pro files remain usable. When only the previous file is present, **Models** shows both its size and the size of the catalog download. To switch, download the file from **Models**, then select **Use this model**. Listen can reuse the scan result when the Fluid file is still the same. It verifies the GGUF before loading and prepares a compatible temporary copy. This requires temporary disk space roughly equal to the download size. The temporary copy is reused until the model file changes or the engine exits. Listen cleans up the engine’s temporary folder during shutdown and restart, including after a forced stop. A failed integrity check leaves the damaged file in place and keeps the download available. A verified download uses a distinct filename when needed.

Listen removes its abandoned download file when it next scans that models folder or starts another download there. The scan leaves active downloads alone. It also removes partial files from older Listen builds if they match a catalog filename and have been untouched for at least 24 hours.

A download can continue as long as it reports new bytes. Listen cancels it after 30 minutes without progress.

Enable **Microphone → Microphone Indicator → Show in flight** for a movable indicator inside X‑Plane. It shows **Idle**, **Waiting for audio** after a PTT request starts, or **Capture** once audio arrives. The window is compact when the requester name is hidden. Set **Background opacity** and **Border opacity** independently. At 0% for both, the icon and status text remain visible. Listen saves the indicator position and settings.

Enable **Prepare microphone in advance** under **Microphone → Audio Input** to initialize the shared audio device ahead of PTT. This option is off by default. Listen starts the stream for the take and stops it between takes. When using the system default, Listen checks that the prepared input still matches it before each take. If the default changed or preparation fails, Listen opens the input on demand. The timing improvement and microphone-use indicator depend on your device and driver.

Select a Vulkan adapter under **Settings → Engine → Compute device** to try GPU inference. The setting applies automatically. The **Engine** panel shows the effective device when it differs from the selection, including CPU fallback. A compatible graphics driver provides the Vulkan runtime.

On an Apple Silicon Mac, install the standard macOS ZIP and choose **Metal · GPU name** in **Compute device**. The helper bundle includes precompiled Metal shaders. The **Engine** panel reports CPU fallback if the model cannot load on the selected GPU.

## Add an interface language

The provider and Diagnostic share the UTF-8 JSON files in `X-Speech-Listen/locales/`. To add Italian, for example, copy `en.json` to `it.json`, translate the values and add `"it": "Italiano"` to `catalog.json`. Keep the keys unchanged. Preserve each formatted string’s `%u` arguments in order, and keep ImGui identifiers out of translations. The bundled fonts cover Latin, Greek and Cyrillic characters. Other scripts may require additional font coverage.

Reload the plugins to discover new catalog entries. A language registered under its X-Plane language code can also be selected automatically. Missing or invalid translations fall back to English entry by entry. The binaries contain a copy of the English catalog for installations missing the language files. X-Plane obtains plugin descriptions at startup and the Diagnostic PTT command description when it registers the command.

## Build and test without the simulator

You need CMake 3.24 or later and Git. On Linux, use Ninja, a C++17 compiler, pkg-config, and the development packages for libcurl and OpenSSL. On Windows, use the Visual Studio 2022 generator targeting x64. CMake fetches pinned dependencies into the build directory. Use `FETCHCONTENT_SOURCE_DIR_<NAME>` to point to a local copy of a dependency.

Set `-DGGML_CCACHE=ON` to use an installed ccache or sccache for local builds.

On Apple Silicon, use the Xcode and Metal toolchains. Metal is enabled by default for a native arm64 build. `-DXSL_METAL=OFF` builds a CPU-only helper. The packaged helper executable is at `X-Speech-Listen/bin/xsl-engine.app/Contents/MacOS/xsl-engine`. Use `--compute metal` with `xsl-check` on a physical Mac to test a model on the GPU.

```sh
cmake -S . -B build/dev -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/dev
ctest --test-dir build/dev --output-on-failure
```

Listen pins upstream transcribe.cpp in [CMakeLists.txt](CMakeLists.txt). [ApplyTranscribeListen.cmake](cmake/ApplyTranscribeListen.cmake) applies Listen's engine patches in order to a build-directory copy with Git. Changes to any of these patches trigger CMake reconfiguration. `FETCHCONTENT_SOURCE_DIR_TRANSCRIBE` accepts the pinned upstream tree or a local fork with the same patch set already applied.

Use the helper to download or verify the catalog model variants and test file transcription and WAV-driven PTT.

```sh
build/dev/xsl-check --engine build/dev/xsl-engine --catalog assets/catalog.json \
  --models /path/to/models --profile parakeet-tdt_ctc-110m/Q6_K \
  --fetch --wav assets/test-en.wav --expect-reference
```

Add `-DXSL_TEST_MODELS=/path/to/models` when configuring CMake to add the catalog transcription test to CTest. With `--expect-reference`, the result must include heading 270 and gear down from the bundled English sample. Add `--reference-language fr` or `--reference-language es` with the corresponding bundled recording to check that the result says the microphone works and gives heading 270. The checker verifies the reported language when you explicitly select it for GigaAM Multilingual v2 or Nemotron. Use `--early-context 320` with a compatible `--profile` to exercise a specific streaming decoding duration in the simulated PTT. For arbitrary WAVs, omit `--expect-reference`. To test a real microphone, keep `--wav assets/test-en.wav` and add `--mic` in place of `--expect-reference`. The WAV checks file transcription first, then the tool prompts you to speak for the PTT test. The regular CTest suite runs without a microphone or X‑Plane. The Windows build uses native file dialogs and the system clipboard. On Linux, the WAV picker uses Zenity or KDialog and copying diagnostics uses `wl-copy` on Wayland or `xclip` on X11, when available.

On an AVX2-capable Linux development machine, the tested configuration uses `-DXSL_LINUX_AVX2=ON`. Build with `-DXSL_VULKAN=ON` and provide Vulkan headers, the loader library, `glslc` and the SPIRV-Headers CMake package. Pass `--compute vulkan` to `xsl-check` to test the first detected adapter. The Windows ZIP automatically selects a compatible ggml CPU backend. The generic backend can exceed the transcription time limits on slower processors.

## License

X‑Speech Listen's source code is available under the MIT license. Dependencies and model weights retain their own licenses. [MIT license](LICENSE)

## Author

Created and maintained by wiksa.

Development assisted by OpenAI Codex.
