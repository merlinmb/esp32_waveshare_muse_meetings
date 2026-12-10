#pragma once
#include <Arduino.h>
#include <functional>

void meetings_begin();                                   // background uploader (Core 0)
void meetings_enqueue(const String &base);               // queue a recording for upload
void meetings_set_toast(std::function<void(const String &)> cb);
size_t meetings_pending();
void meetings_push_all();                                // queue every recording not on the server and upload now
bool meetings_push_active();                             // true until that run finishes, fails or is blocked (toasts the outcome)

// Meetings server REST API (X-Upload-Token). "" on failure.
String meetings_list_recent(int n = 5);                  // newest processed notes, one line each
String meetings_search_notes(const String &query);       // /api/ask: an answer from the user's notes
String meetings_summary(const String &base);             // the processed note for an uploaded recording
