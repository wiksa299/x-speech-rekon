#ifndef XSPEECH_LISTEN_H
#define XSPEECH_LISTEN_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XSL_PROVIDER_SIGNATURE "wiksa.x-speech-listen"
#define XSL_DATAREF_SERVICE_READY "xspeech_listen/service/ready"
#define XSL_DATAREF_MODEL_STATE "xspeech_listen/model/state"
#define XSL_DATAREF_PTT_BUSY "xspeech_listen/ptt/busy"
#define XSL_ABI_VERSION 1u
#define XSL_MESSAGE_REQUEST 0x58534C01
#define XSL_MESSAGE_EVENT 0x58534C02
#define XSL_MAX_TERMS 256u
#define XSL_MAX_TERM_BYTES 96u
#define XSL_MAX_VOCABULARY_BYTES 16384u
#define XSL_MAX_TEXT_BYTES 8192u
#define XSL_MAX_CANDIDATES 4u
#define XSL_DEFAULT_MONITOR_GAIN_PERCENT 10u
#define XSL_MAX_MONITOR_GAIN_PERCENT 100u

enum XslOperation {
    XSL_SUBSCRIBE = 1,
    XSL_UNSUBSCRIBE = 2,
    XSL_GET_STATUS = 3,
    XSL_SET_VOCABULARY = 4,
    XSL_PTT_BEGIN = 5,
    XSL_PTT_END = 6,
    XSL_PTT_CANCEL = 7
};

enum XslStatus {
    XSL_OK = 0,
    XSL_SERVICE_UNAVAILABLE = 1,
    XSL_BAD_VERSION = 2,
    XSL_BAD_REQUEST = 3,
    XSL_NOT_SUBSCRIBED = 4,
    XSL_BUSY = 5,
    XSL_MODEL_UNAVAILABLE = 6,
    XSL_MIC_UNAVAILABLE = 7,
    XSL_ENGINE_LOST = 8,
    XSL_ENGINE_RESTARTING = 9,
    XSL_TIMEOUT = 10,
    XSL_CANCELLED = 11,
    XSL_NO_AUDIO = 12,
    XSL_NO_SPEECH = 13,
    XSL_STALE_SESSION = 14,
    XSL_OUTPUT_TRUNCATED = 15,
    XSL_ENGINE_ERROR = 16,
    XSL_VOCABULARY_LIMIT = 17,
    XSL_ENGINE_DISABLED = 18,
    XSL_ENGINE_SUSPENDED = 19
};

enum XslVocabulary {
    XSL_VOCAB_NONE = 0,
    XSL_VOCAB_APPLIED = 1,
    XSL_VOCAB_UNSUPPORTED = 2
};

enum XslEventKind {
    XSL_CAPTURE_STARTED = 1,
    XSL_RESULT = 2,
    XSL_SERVICE_STOPPED = 3
};

enum XslStage {
    XSL_STAGE_NONE = 0,
    XSL_STAGE_CAPTURE_START = 1,
    XSL_STAGE_CAPTURE = 2,
    XSL_STAGE_TRANSCRIPTION = 3
};

enum XslModelState {
    XSL_MODEL_MISSING = 0,
    XSL_MODEL_UNLOADED = 1,
    XSL_MODEL_LOADING = 2,
    XSL_MODEL_READY = 3
};

typedef struct XslString {
    const char *data;
    uint32_t bytes;
} XslString;

/* Send synchronously from an XPLM callback. Initialize to zero, then set
 * version, size, operation and status = XSL_SERVICE_UNAVAILABLE before sending.
 * For SET_VOCABULARY, pointers need only live until the call returns.
 * BEGIN fills session. END and CANCEL take that same session.
 * GET_STATUS also works before subscribing. For SUBSCRIBE and GET_STATUS,
 * status describes the request, and service_status describes availability.
 * BUSY can last through transcription after PTT_END. */
typedef struct XslRequest {
    uint32_t version;
    uint32_t struct_size;
    uint32_t operation;
    uint32_t status;
    uint64_t session;
    const XslString *terms;
    uint32_t term_count;
    uint32_t model_state;
    uint32_t supports_vocabulary;
    uint32_t service_status;
    char model_id[64];
    char quantization[16];
} XslRequest;

/* Optional PTT_BEGIN payload. Pass &request with request.struct_size set to
 * sizeof(XslPttBeginRequest). The provider's monitoring preference must be enabled.
 * The value overrides the provider's monitoring volume for this session only.
 * It affects playback only. Zero mutes monitoring. The base XslRequest uses
 * the provider's configured volume. */
typedef struct XslPttBeginRequest {
    XslRequest request;
    uint32_t monitor_gain_percent;
} XslPttBeginRequest;

/* Callback-scoped event. Check version and XSL_EVENT_BASE_SIZE before
 * reading the base event. Copy anything needed after the callback returns.
 * SERVICE_STOPPED has session zero and ends the subscription and its PTT.
 * Text is usable only for a successful terminal result. When available,
 * candidates are ordered by the decoder and candidates[0] matches text.
 * Copy both the strings and their byte lengths before returning. Check
 * struct_size >= sizeof(XslEvent) before accessing the candidate fields. */
typedef struct XslEvent {
    uint32_t version;
    uint32_t struct_size;
    uint32_t kind;
    uint32_t status;
    uint64_t session;
    uint32_t vocabulary;
    uint32_t stage;
    uint32_t capture_ms;
    uint32_t compute_ms; /* Wall time inside decoding calls, excluding model load and audio wait. */
    const char *text;
    const char *model_id;
    const char *revision;
    const char *quantization;
    const char *language;
    uint32_t candidate_count;
    const XslString *candidates;
} XslEvent;

/* Size of the event prefix through language. */
#define XSL_EVENT_BASE_SIZE offsetof(XslEvent, candidate_count)

#ifdef __cplusplus
}
#endif
#endif
