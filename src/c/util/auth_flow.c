/*
 * Copyright 2025 Google LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "auth_flow.h"
#include "auth_entry_window.h"
#include "logging.h"
#include "memory/malloc.h"
#include "memory/sdk.h"
#include "persist_keys.h"
#include "result_window.h"

#include <pebble.h>

// Keep this below the phone-side auth timeout so the phone normally reports a
// concrete error before the watch gives up.
#define AUTH_RESPONSE_TIMEOUT_MS 45000

// Telegram has used 5-digit and 6-digit login codes. Accept any length up to
// this cap so the watch doesn't have to know the current code length.
#define AUTH_CODE_MAX_LENGTH 10

static AuthFlowCompleteCallback s_complete_callback = NULL;
static bool s_waiting_for_code = false;
static char s_agent_username[64];
static AppTimer* s_response_timer = NULL;
static Window* s_waiting_window = NULL;

static void prv_cancel_response_timer(void) {
  if (s_response_timer) {
    app_timer_cancel(s_response_timer);
    s_response_timer = NULL;
  }
}

static void prv_waiting_window_unloaded(Window* window) {
  if (s_waiting_window == window) {
    s_waiting_window = NULL;
  }
}

static void prv_dismiss_waiting(void) {
  if (!s_waiting_window) return;
  Window* window = s_waiting_window;
  s_waiting_window = NULL;
  if (window_stack_contains_window(window)) {
    window_stack_remove(window, false);
  }
}

static void prv_show_waiting(const char* title) {
  prv_dismiss_waiting();
  s_waiting_window = result_window_push_loading(title, GColorWhite, AUTH_RESPONSE_TIMEOUT_MS);
  result_window_set_unload_callback(s_waiting_window, prv_waiting_window_unloaded);
}

static void prv_response_timed_out(void* context) {
  s_response_timer = NULL;
  if (!s_complete_callback) return;
  SQUIRE_LOG(APP_LOG_LEVEL_WARNING, "Timed out waiting for phone auth response");
  s_waiting_for_code = false;
  AuthFlowCompleteCallback cb = s_complete_callback;
  s_complete_callback = NULL;
  prv_dismiss_waiting();
  result_window_push_centered_persistent("No Response",
                                         "The phone did not answer. Make sure the Pebble app is open and connected, then try again.",
                                         GColorWhite);
  cb(false, NULL);
}

static void prv_arm_response_timer(void) {
  prv_cancel_response_timer();
  s_response_timer = app_timer_register(AUTH_RESPONSE_TIMEOUT_MS, prv_response_timed_out, NULL);
}

static void prv_cancel(void) {
  prv_cancel_response_timer();
  prv_dismiss_waiting();
  s_complete_callback = NULL;
  s_waiting_for_code = false;
  s_agent_username[0] = '\0';
}

static void prv_phone_entered(const char* value) {
  if (!value || strlen(value) == 0) return;

  // Keep the confirmed number so a retry doesn't require typing it again.
  status_t save_status = persist_write_string(PERSIST_KEY_AUTH_PHONE, value);
  if (save_status < 0) {
    SQUIRE_LOG(APP_LOG_LEVEL_WARNING, "Failed to save auth phone number: %d", save_status);
  }

  char normalized[20];
  snprintf(normalized, sizeof(normalized), "+%s", value);

  DictionaryIterator *iter;
  AppMessageResult result = app_message_outbox_begin(&iter);
  if (result != APP_MSG_OK) {
    SQUIRE_LOG(APP_LOG_LEVEL_WARNING, "Failed to prepare auth outbox: %d", result);
    result_window_push_centered_persistent("Error", "Could not send to phone. Try again.", GColorWhite);
    return;
  }
  dict_write_cstring(iter, MESSAGE_KEY_TELEGRAM_START_AUTH, normalized);
  result = app_message_outbox_send();
  if (result != APP_MSG_OK) {
    SQUIRE_LOG(APP_LOG_LEVEL_WARNING, "Failed to send auth message: %d", result);
    result_window_push_centered_persistent("Error", "Could not send to phone. Try again.", GColorWhite);
    return;
  }

  s_waiting_for_code = true;
  // Give the user feedback while the phone contacts Telegram. The code entry
  // screen will be pushed when TELEGRAM_CODE_SENT arrives.
  prv_show_waiting("Connecting");
  prv_arm_response_timer();
}

static void prv_code_entered(const char* value) {
  if (!value || strlen(value) == 0) return;

  DictionaryIterator *iter;
  AppMessageResult result = app_message_outbox_begin(&iter);
  if (result != APP_MSG_OK) {
    SQUIRE_LOG(APP_LOG_LEVEL_WARNING, "Failed to prepare auth outbox: %d", result);
    result_window_push_centered_persistent("Error", "Could not send to phone. Try again.", GColorWhite);
    return;
  }
  dict_write_cstring(iter, MESSAGE_KEY_TELEGRAM_PROVIDE_CODE, value);
  result = app_message_outbox_send();
  if (result != APP_MSG_OK) {
    SQUIRE_LOG(APP_LOG_LEVEL_WARNING, "Failed to send auth message: %d", result);
    result_window_push_centered_persistent("Error", "Could not send to phone. Try again.", GColorWhite);
    return;
  }

  prv_show_waiting("Verifying");
  prv_arm_response_timer();
}

void auth_flow_start(AuthFlowCompleteCallback callback) {
  if (s_complete_callback && s_waiting_for_code) {
    // Don't silently throw away a request that is already in flight. The
    // response timer will clear it if the phone never answers.
    result_window_push_centered("Still Waiting",
                                "Telegram has not responded yet. Wait for the code or try again shortly.",
                                GColorWhite, 4000);
    return;
  }
  prv_cancel_response_timer();
  prv_dismiss_waiting();
  s_complete_callback = callback;
  s_waiting_for_code = false;
  s_agent_username[0] = '\0';

  char saved_phone[20];
  saved_phone[0] = '\0';
  int saved_length = persist_read_string(PERSIST_KEY_AUTH_PHONE, saved_phone, sizeof(saved_phone));
  if (saved_length <= 0) {
    saved_phone[0] = '\0';
  }
  auth_entry_window_push_with_value("Phone Number", 15, true,
                                    saved_phone[0] ? saved_phone : NULL,
                                    prv_phone_entered, prv_cancel);
}

void auth_flow_handle_message(uint32_t key, const char* value) {
  if (key == MESSAGE_KEY_TELEGRAM_CODE_SENT) {
    prv_cancel_response_timer();
    prv_dismiss_waiting();
    if (s_waiting_for_code) {
      // Clear this so a duplicate CODE_SENT doesn't stack another code window.
      s_waiting_for_code = false;
      auth_entry_window_push_with_prefix("Enter Code", AUTH_CODE_MAX_LENGTH, false, prv_code_entered, prv_cancel);
    }
  } else if (key == MESSAGE_KEY_TELEGRAM_CONNECTED) {
    prv_cancel_response_timer();
    prv_dismiss_waiting();
    if (value) {
      snprintf(s_agent_username, sizeof(s_agent_username), "%s", value);
    } else {
      s_agent_username[0] = '\0';
    }
    if (s_complete_callback) {
      AuthFlowCompleteCallback cb = s_complete_callback;
      s_complete_callback = NULL;
      s_waiting_for_code = false;
      cb(true, s_agent_username[0] ? s_agent_username : NULL);
      s_agent_username[0] = '\0';
    }
  } else if (key == MESSAGE_KEY_TELEGRAM_AUTH_ERROR) {
    prv_cancel_response_timer();
    prv_dismiss_waiting();
    const char* message = (value && value[0])
        ? value
        : "Could not sign in to Telegram. Please try again.";
    result_window_push_centered_persistent("Auth Failed", message, GColorWhite);
    if (s_complete_callback) {
      AuthFlowCompleteCallback cb = s_complete_callback;
      s_complete_callback = NULL;
      s_waiting_for_code = false;
      cb(false, NULL);
    }
  }
}

void auth_flow_cancel(void) {
  prv_cancel();
}
