#pragma once

#include "cJSON.h"

/* Device-side MCP server (JSON-RPC 2.0 over the xiaozhi WebSocket "mcp"
 * envelope). Exposes U disk music and speaker volume tools to the cloud LLM. */

void mcp_server_init(void);

/* Handles one JSON-RPC request object (the "payload" of an inbound "mcp"
 * message). Returns a newly allocated JSON string with the response, or NULL
 * when the message is a notification and needs no reply. Free with cJSON_free. */
char *mcp_server_handle(const cJSON *payload);
