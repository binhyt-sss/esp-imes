#pragma once

typedef enum {
    SPEECH_CMD_CAPTURE = 1, // "capture" / "take a photo"
    SPEECH_CMD_START   = 2, // "start"
    SPEECH_CMD_STOP    = 3, // "stop"
    SPEECH_CMD_SING    = 4, // "sing a song"
} speech_cmd_t;

void speech_task(void *pvParameter);
