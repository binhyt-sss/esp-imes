#pragma once

#include <stdbool.h>

// Configure uploader auth token (Bearer)
void uploader_set_token(const char *token);

// Configure legacy HTTP server and camera id
void uploader_set_server(const char *host, int camera_id);
