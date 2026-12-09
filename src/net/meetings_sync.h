#pragma once
#include <Arduino.h>
#include <functional>

void meetings_begin();                                   // background uploader (Core 0)
void meetings_enqueue(const String &base);               // queue a recording for upload
void meetings_set_toast(std::function<void(const String &)> cb);
size_t meetings_pending();

// MCP JSON-RPC 2.0 client. Returns concatenated text content, or "" on failure.
String mcp_call_tool(const char *tool, const String &args_json);
String meetings_list_recent(int n = 5);
String meetings_search_notes(const String &query);
bool meetings_push_bookmark(const String &base, uint32_t offset_s, const String &label);
String meetings_summary(const String &base);             // transcript summary + action items (sidecar, then server)
