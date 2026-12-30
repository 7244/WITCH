#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <iostream>
//#include <gio/gio.h>
// build with -DMD_SCR_DEBUG_PRINTS to trace portal/PipeWire capture

// Wayland protocol headers - generated from .xml files
// https://raw.githubusercontent.com/swaywm/wlr-protocols/master/unstable/wlr-screencopy-unstable-v1.xml
// xdg-output-unstable-v1.xml Is usually found from system headers /usr/share/wayland-protocols/unstable/xdg-output/
// Generating headers and source files:
// 
// wayland-scanner client-header wlr-screencopy-unstable-v1.xml wlr-screencopy-unstable-v1-client-protocol.h
// wayland-scanner private-code wlr-screencopy-unstable-v1.xml wlr-screencopy-unstable-v1-protocol.c
// 
// wayland-scanner client-header xdg-output-unstable-v1.xml xdg-output-unstable-v1-client-protocol.h
// wayland-scanner private-code xdg-output-unstable-v1.xml xdg-output-unstable-v1-protocol.c
// 
// Link: -lwayland-client including the .c files
#include <wayland-client.h>
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

//Link: -ldbus-1 -lpipewire-0.3 -lspa-0.2
#include <dbus/dbus.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/type-info.h>
#include <spa/debug/types.h>
#include <spa/param/buffers.h>
#include <spa/pod/builder.h>
#include <poll.h>

#ifndef DRM_FORMAT_MOD_INVALID
  #define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL
#endif

// GPU frames (DMA-BUF): the desktop copies its picture into a buffer on the graphics card, and the program reads
// that one. Without it GNOME copies every frame from the card into memory itself, on the thread that draws the whole
// desktop, and everything on the screen slows down while sharing (a 163 fps window drew 45). The reader is the
// program's (fan reads the buffer with Vulkan); set before MD_SCR_open. Without one, frames come through memory
typedef struct {
  // the DRM modifiers (memory layouts) the reader can import a B8G8R8A8 picture in, at most max. 0: none
  int (*modifiers)(uint64_t* out, int max);
  // copies the picture in the buffer into dst, 1 when done
  int (*read)(int fd, uint32_t offset, uint32_t stride, uint64_t modifier, uint32_t width, uint32_t height,
    uint8_t* dst, uint32_t dst_stride);
  // the stream's buffers changed or the capture closed: imported buffers are let go
  void (*reset)(void);
} MD_SCR_dmabuf_reader_t;
static MD_SCR_dmabuf_reader_t MD_SCR_dmabuf_reader = { 0 };

typedef struct {
  struct pw_loop* loop;
  struct pw_context* context;
  struct pw_core* core;
  struct pw_stream* stream;
  struct spa_hook stream_listener;
  uint8_t* frame_data;
  size_t frame_size;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t format;
  int frame_ready;
  int capture_failed;
  int connected;
  // GPU frames (MD_SCR_dmabuf_reader_t): asked for on GNOME when the reader can import some layout
  int is_gnome;
  uint64_t modifiers[32];
  int n_modifiers;
  int dmabuf;            // the agreed format is a GPU buffer
  uint64_t modifier;     // its layout
  int fixed;             // the layout was picked (fixed_modifier), asked for alone
  uint64_t fixed_modifier;
  int dmabuf_off;        // gave up on GPU frames, memory from here on
  int dmabuf_frames;     // read fine
  int dmabuf_failures;   // reads in a row that failed
  int dmabuf_empty_reads;
  int renegotiate;       // set in a callback, done in MD_SCR_read
} pipewire_ctx_t;

typedef struct {
  struct wl_display* display;
  struct wl_registry* registry;
  struct wl_compositor* compositor;
  struct wl_shm* shm;
  struct zwlr_screencopy_manager_v1* screencopy_manager;
  struct zxdg_output_manager_v1* output_manager;
  struct wl_output* output;
  struct zxdg_output_v1* xdg_output;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t format;
  int shm_fd;
  uint8_t* shm_data;
  size_t shm_size;
  struct wl_buffer* buffer;
  struct zwlr_screencopy_frame_v1* frame;
  int done;
  int failed;
  int geometry_received;
} wayland_screencap_t;

typedef enum {
  MD_SCR_METHOD_AUTO = 0,
  MD_SCR_METHOD_PORTAL_PIPEWIRE,
  MD_SCR_METHOD_WLR_SCREENCOPY,
} MD_SCR_Method_t;

typedef struct {
  MD_SCR_Method_t method;
  MD_SCR_Geometry_t Geometry;
  pipewire_ctx_t* pw_ctx;
  wayland_screencap_t* wl_ctx;
  char* portal_session_handle;
  uint32_t portal_source_id;
} MD_SCR_t;

// Portal state tracking
typedef struct {
  char* session_handle;
  uint32_t source_id;
  int create_session_done;
  int select_sources_done;
  int start_done;
  int failed;
  char* request_path;
} portal_state_t;

static portal_state_t portal_state = { 0 };

// The portal's restore token (ScreenCast version 4): given back to SelectSources, the same screen or window is shared
// again without the dialog. Set before MD_SCR_open; after it, it holds the token the portal gave for this share
#define MD_SCR_HAS_RESTORE_TOKEN 1
char MD_SCR_restore_token[512] = { 0 };
void MD_SCR_set_restore_token(const char* token) {
  snprintf(MD_SCR_restore_token, sizeof(MD_SCR_restore_token), "%s", token ? token : "");
}
const char* MD_SCR_get_restore_token(void) {
  return MD_SCR_restore_token;
}

// Wayland screencopy implementation (keeping your existing code)
static void registry_global(void* data, struct wl_registry* registry, uint32_t id, const char* interface, uint32_t version) {
  wayland_screencap_t* ctx = (wayland_screencap_t*)data;
  if (strcmp(interface, wl_compositor_interface.name) == 0) {
    ctx->compositor = (struct wl_compositor*)wl_registry_bind(registry, id, &wl_compositor_interface, 4);
  }
  else if (strcmp(interface, wl_shm_interface.name) == 0) {
    ctx->shm = (struct wl_shm*)wl_registry_bind(registry, id, &wl_shm_interface, 1);
  }
  else if (strcmp(interface, wl_output_interface.name) == 0) {
    ctx->output = (struct wl_output*)wl_registry_bind(registry, id, &wl_output_interface, 3);
  }
  else if (strcmp(interface, zwlr_screencopy_manager_v1_interface.name) == 0) {
    ctx->screencopy_manager = (struct zwlr_screencopy_manager_v1*)wl_registry_bind(
      registry, id, &zwlr_screencopy_manager_v1_interface, 3);
  }
  else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
    ctx->output_manager = (struct zxdg_output_manager_v1*)wl_registry_bind(
      registry, id, &zxdg_output_manager_v1_interface, 2);
  }
}

static void registry_global_remove(void* data, struct wl_registry* registry, uint32_t id) {}

static const struct wl_registry_listener registry_listener = {
  .global = registry_global,
  .global_remove = registry_global_remove,
};

static void xdg_output_logical_position(void* data, struct zxdg_output_v1* output, int32_t x, int32_t y) {}

static void xdg_output_logical_size(void* data, struct zxdg_output_v1* output, int32_t width, int32_t height) {
  wayland_screencap_t* ctx = (wayland_screencap_t*)data;
  ctx->width = width;
  ctx->height = height;
  ctx->geometry_received = 1;
}

static void xdg_output_done(void* data, struct zxdg_output_v1* output) {
  wayland_screencap_t* ctx = (wayland_screencap_t*)data;
  ctx->geometry_received = 1;
}

static void xdg_output_name(void* data, struct zxdg_output_v1* output, const char* name) {}
static void xdg_output_description(void* data, struct zxdg_output_v1* output, const char* desc) {}

static const struct zxdg_output_v1_listener xdg_output_listener = {
    .logical_position = xdg_output_logical_position,
    .logical_size = xdg_output_logical_size,
    .done = xdg_output_done,
    .name = xdg_output_name,
    .description = xdg_output_description,
};

static DBusHandlerResult portal_signal_handler(DBusConnection* connection, DBusMessage* message, void* user_data) {
  if (!dbus_message_is_signal(message, "org.freedesktop.portal.Request", "Response")) {
    return DBUS_HANDLER_RESULT_HANDLED;
  }

  const char* path = dbus_message_get_path(message);
  if (!path) {
    return DBUS_HANDLER_RESULT_HANDLED;
  }

#ifdef MD_SCR_DEBUG_PRINTS
  printf("Received Response signal from path: %s\n", path);
#endif

  DBusMessageIter args, results_iter, dict_entry, variant_iter;
  uint32_t response_code;

  if (!dbus_message_iter_init(message, &args)) {
    printf("Failed to initialize message iterator\n");
    return DBUS_HANDLER_RESULT_HANDLED;
  }

  if (dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_UINT32) {
    dbus_message_iter_get_basic(&args, &response_code);
    dbus_message_iter_next(&args);
  }

#ifdef MD_SCR_DEBUG_PRINTS
  printf("Response code: %u\n", response_code);
#endif

  if (response_code != 0) {
    printf("Portal request failed with code: %u\n", response_code);
    portal_state.failed = 1;
    return DBUS_HANDLER_RESULT_HANDLED;
  }

  // Check if this is a CreateSession response
  if (strstr(path, "create_") && !portal_state.create_session_done) {
    if (dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_ARRAY) {
      dbus_message_iter_recurse(&args, &results_iter);
      while (dbus_message_iter_get_arg_type(&results_iter) == DBUS_TYPE_DICT_ENTRY) {
        dbus_message_iter_recurse(&results_iter, &dict_entry);
        const char* key = NULL;
        if (dbus_message_iter_get_arg_type(&dict_entry) == DBUS_TYPE_STRING) {
          dbus_message_iter_get_basic(&dict_entry, &key);
          dbus_message_iter_next(&dict_entry);
          if (key && strcmp(key, "session_handle") == 0) {
            if (dbus_message_iter_get_arg_type(&dict_entry) == DBUS_TYPE_VARIANT) {
              dbus_message_iter_recurse(&dict_entry, &variant_iter);
              if (dbus_message_iter_get_arg_type(&variant_iter) == DBUS_TYPE_OBJECT_PATH ||
                dbus_message_iter_get_arg_type(&variant_iter) == DBUS_TYPE_STRING) {
                const char* session_handle;
                dbus_message_iter_get_basic(&variant_iter, &session_handle);
                if (portal_state.session_handle) {
                  free(portal_state.session_handle);
                }
                portal_state.session_handle = strdup(session_handle);
                portal_state.create_session_done = 1;
#ifdef MD_SCR_DEBUG_PRINTS
                printf("Received session handle: %s\n", portal_state.session_handle);
#endif
              }
            }
          }
        }
        dbus_message_iter_next(&results_iter);
      }
    }
  }
  // Check if this is a SelectSources response  
  else if (strstr(path, "select_") && !portal_state.select_sources_done) {
    portal_state.select_sources_done = 1;
#ifdef MD_SCR_DEBUG_PRINTS
    printf("SelectSources completed\n");
#endif
  }
  // Check if this is a Start response
  else if (strstr(path, "start_") && !portal_state.start_done) {
    // the token given in is used up, this response gives the next one (or none)
    MD_SCR_restore_token[0] = 0;
    if (dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_ARRAY) {
      dbus_message_iter_recurse(&args, &results_iter);
      while (dbus_message_iter_get_arg_type(&results_iter) == DBUS_TYPE_DICT_ENTRY) {
        dbus_message_iter_recurse(&results_iter, &dict_entry);
        const char* key = NULL;
        if (dbus_message_iter_get_arg_type(&dict_entry) == DBUS_TYPE_STRING) {
          dbus_message_iter_get_basic(&dict_entry, &key);
          dbus_message_iter_next(&dict_entry);
          if (key && strcmp(key, "restore_token") == 0 && dbus_message_iter_get_arg_type(&dict_entry) == DBUS_TYPE_VARIANT) {
            DBusMessageIter token_iter;
            dbus_message_iter_recurse(&dict_entry, &token_iter);
            if (dbus_message_iter_get_arg_type(&token_iter) == DBUS_TYPE_STRING) {
              const char* token = NULL;
              dbus_message_iter_get_basic(&token_iter, &token);
              MD_SCR_set_restore_token(token);
            }
          }
          if (key && strcmp(key, "streams") == 0) {
            if (dbus_message_iter_get_arg_type(&dict_entry) == DBUS_TYPE_VARIANT) {
              dbus_message_iter_recurse(&dict_entry, &variant_iter);
              if (dbus_message_iter_get_arg_type(&variant_iter) == DBUS_TYPE_ARRAY) {
                DBusMessageIter streams_iter, stream_iter;
                dbus_message_iter_recurse(&variant_iter, &streams_iter);
                if (dbus_message_iter_get_arg_type(&streams_iter) == DBUS_TYPE_STRUCT) {
                  dbus_message_iter_recurse(&streams_iter, &stream_iter);
                  if (dbus_message_iter_get_arg_type(&stream_iter) == DBUS_TYPE_UINT32) {
                    dbus_message_iter_get_basic(&stream_iter, &portal_state.source_id);
                    portal_state.start_done = 1;
#ifdef MD_SCR_DEBUG_PRINTS
                    printf("Portal source ID: %u\n", portal_state.source_id);
#endif
                  }
                }
              }
            }
          }
        }
        dbus_message_iter_next(&results_iter);
      }
    }
  }

  return DBUS_HANDLER_RESULT_HANDLED;
}

static void cleanup_resources(DBusMessage* reply, DBusConnection* conn, DBusMessage* msg, DBusError* error) {
  if (reply) dbus_message_unref(reply);
  if (msg) dbus_message_unref(msg);
  if (dbus_error_is_set(error)) dbus_error_free(error);
  if (conn) {
    dbus_connection_remove_filter(conn, portal_signal_handler, NULL);
    dbus_connection_unref(conn);
  }
  if (portal_state.session_handle) {
    free(portal_state.session_handle);
    portal_state.session_handle = NULL;
  }
  if (portal_state.request_path) {
    free(portal_state.request_path);
    portal_state.request_path = NULL;
  }
}

// set from another thread to give up waiting for the share dialog (the app closes, the share was stopped)
static volatile int MD_SCR_portal_cancel = 0;
static inline void MD_SCR_cancel_portal(void) { MD_SCR_portal_cancel = 1; }
#define MD_SCR_HAS_CANCEL_PORTAL

// closes the portal session, and with it a share dialog that is still open: the connection is the shared session bus,
// which stays open, so without this a dialog that was given up on stays on screen and the next try adds another
static void portal_close_session(DBusConnection* conn) {
  if (!conn || !portal_state.session_handle) return;
  DBusMessage* close_msg = dbus_message_new_method_call("org.freedesktop.portal.Desktop",
    portal_state.session_handle, "org.freedesktop.portal.Session", "Close");
  if (!close_msg) return;
  dbus_connection_send(conn, close_msg, NULL);
  dbus_connection_flush(conn);
  dbus_message_unref(close_msg);
}

static int portal_request_screenshare(MD_SCR_t* scr) {
  DBusConnection* conn = NULL;
  DBusMessage* msg = NULL;
  DBusMessage* reply = NULL;
  DBusError error;
  int result = -1;
  char session_token[256];
  char start_token[256];
  char create_token[256];
  char select_token[256];

  memset(&portal_state, 0, sizeof(portal_state));
  MD_SCR_portal_cancel = 0;

  long timestamp = time(NULL);
  pid_t pid = getpid();
  snprintf(session_token, sizeof(session_token), "session_%d_%ld", pid, timestamp);
  snprintf(start_token, sizeof(start_token), "start_%d_%ld", pid, timestamp + 1);
  snprintf(create_token, sizeof(create_token), "create_%d_%ld", pid, timestamp + 2);
  snprintf(select_token, sizeof(select_token), "select_%d_%ld", pid, timestamp + 3);

#ifdef MD_SCR_DEBUG_PRINTS
  printf("Using tokens: session=%s, create=%s, select=%s, start=%s\n",
    session_token, create_token, select_token, start_token);
#endif

  dbus_error_init(&error);
  conn = dbus_bus_get(DBUS_BUS_SESSION, &error);
  if (dbus_error_is_set(&error)) {
    printf("D-Bus connection error: %s\n", error.message);
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  char match_rule[512];
  snprintf(match_rule, sizeof(match_rule),
    "type='signal',"
    "sender='org.freedesktop.portal.Desktop',"
    "interface='org.freedesktop.portal.Request',"
    "member='Response'");

  dbus_bus_add_match(conn, match_rule, &error);
  if (dbus_error_is_set(&error)) {
    printf("Failed to add match rule: %s\n", error.message);
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  dbus_connection_add_filter(conn, portal_signal_handler, NULL, NULL);
  dbus_connection_flush(conn);

  // Step 1: Create Session
#ifdef MD_SCR_DEBUG_PRINTS
  printf("Step 1: Creating session...\n");
#endif

  msg = dbus_message_new_method_call("org.freedesktop.portal.Desktop",
    "/org/freedesktop/portal/desktop",
    "org.freedesktop.portal.ScreenCast",
    "CreateSession");
  if (!msg) {
    printf("Failed to create CreateSession message\n");
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  DBusMessageIter args, options, option, variant;
  dbus_message_iter_init_append(msg, &args);

  if (!dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &options)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  const char* session_token_key = "session_handle_token";
  const char* session_token_ptr = session_token;
  if (!dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, NULL, &option) ||
    !dbus_message_iter_append_basic(&option, DBUS_TYPE_STRING, &session_token_key) ||
    !dbus_message_iter_open_container(&option, DBUS_TYPE_VARIANT, "s", &variant) ||
    !dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &session_token_ptr) ||
    !dbus_message_iter_close_container(&option, &variant) ||
    !dbus_message_iter_close_container(&options, &option)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  const char* handle_token_key = "handle_token";
  const char* create_token_ptr = create_token;
  if (!dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, NULL, &option) ||
    !dbus_message_iter_append_basic(&option, DBUS_TYPE_STRING, &handle_token_key) ||
    !dbus_message_iter_open_container(&option, DBUS_TYPE_VARIANT, "s", &variant) ||
    !dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &create_token_ptr) ||
    !dbus_message_iter_close_container(&option, &variant) ||
    !dbus_message_iter_close_container(&options, &option)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  if (!dbus_message_iter_close_container(&args, &options)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  reply = dbus_connection_send_with_reply_and_block(conn, msg, 10000, &error);
  if (dbus_error_is_set(&error)) {
    printf("CreateSession error: %s\n", error.message);
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  if (reply) {
    dbus_message_unref(reply);
    reply = NULL;
  }
  dbus_message_unref(msg);
  msg = NULL;

#ifdef MD_SCR_DEBUG_PRINTS
  printf("Waiting for CreateSession response...\n");
#endif

  int timeout = 15000;
  while (!portal_state.create_session_done && !portal_state.failed && timeout > 0) {
    dbus_connection_read_write_dispatch(conn, 100);
    timeout -= 100;
    usleep(100000);
  }

  if (!portal_state.create_session_done || portal_state.failed) {
    printf("CreateSession failed or timed out\n");
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  // Step 2: Select Sources
#ifdef MD_SCR_DEBUG_PRINTS
  printf("Step 2: Selecting sources...\n");
#endif

  msg = dbus_message_new_method_call("org.freedesktop.portal.Desktop",
    "/org/freedesktop/portal/desktop",
    "org.freedesktop.portal.ScreenCast",
    "SelectSources");
  if (!msg) {
    printf("Failed to create SelectSources message\n");
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  dbus_message_iter_init_append(msg, &args);

  const char* session_handle_ptr = portal_state.session_handle;
  if (!dbus_message_iter_append_basic(&args, DBUS_TYPE_OBJECT_PATH, &session_handle_ptr)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  if (!dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &options)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  const char* select_token_ptr = select_token;
  if (!dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, NULL, &option) ||
    !dbus_message_iter_append_basic(&option, DBUS_TYPE_STRING, &handle_token_key) ||
    !dbus_message_iter_open_container(&option, DBUS_TYPE_VARIANT, "s", &variant) ||
    !dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &select_token_ptr) ||
    !dbus_message_iter_close_container(&option, &variant) ||
    !dbus_message_iter_close_container(&options, &option)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  const char* types_key = "types";
  uint32_t source_type = 3; // Monitor or window, the portal asks which
  if (!dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, NULL, &option) ||
    !dbus_message_iter_append_basic(&option, DBUS_TYPE_STRING, &types_key) ||
    !dbus_message_iter_open_container(&option, DBUS_TYPE_VARIANT, "u", &variant) ||
    !dbus_message_iter_append_basic(&variant, DBUS_TYPE_UINT32, &source_type) ||
    !dbus_message_iter_close_container(&option, &variant) ||
    !dbus_message_iter_close_container(&options, &option)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  // the portal draws the mouse pointer into the picture while it is showing, and leaves it out when an
  // application hides it (a game does), so viewers see what the user sees
  const char* cursor_mode_key = "cursor_mode";
  uint32_t cursor_mode_val = 2; // embedded
  if (!dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, NULL, &option) ||
    !dbus_message_iter_append_basic(&option, DBUS_TYPE_STRING, &cursor_mode_key) ||
    !dbus_message_iter_open_container(&option, DBUS_TYPE_VARIANT, "u", &variant) ||
    !dbus_message_iter_append_basic(&variant, DBUS_TYPE_UINT32, &cursor_mode_val) ||
    !dbus_message_iter_close_container(&option, &variant) ||
    !dbus_message_iter_close_container(&options, &option)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  const char* multiple_key = "multiple";
  dbus_bool_t multiple_val = FALSE;
  if (!dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, NULL, &option) ||
    !dbus_message_iter_append_basic(&option, DBUS_TYPE_STRING, &multiple_key) ||
    !dbus_message_iter_open_container(&option, DBUS_TYPE_VARIANT, "b", &variant) ||
    !dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &multiple_val) ||
    !dbus_message_iter_close_container(&option, &variant) ||
    !dbus_message_iter_close_container(&options, &option)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  // 2: the choice is kept until the user revokes it, the portal answers Start with a token for it. A portal older
  // than version 4 ignores both
  const char* persist_key = "persist_mode";
  uint32_t persist_val = 2;
  if (!dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, NULL, &option) ||
    !dbus_message_iter_append_basic(&option, DBUS_TYPE_STRING, &persist_key) ||
    !dbus_message_iter_open_container(&option, DBUS_TYPE_VARIANT, "u", &variant) ||
    !dbus_message_iter_append_basic(&variant, DBUS_TYPE_UINT32, &persist_val) ||
    !dbus_message_iter_close_container(&option, &variant) ||
    !dbus_message_iter_close_container(&options, &option)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }
  if (MD_SCR_restore_token[0]) {
    const char* restore_key = "restore_token";
    const char* restore_val = MD_SCR_restore_token;
    if (!dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, NULL, &option) ||
      !dbus_message_iter_append_basic(&option, DBUS_TYPE_STRING, &restore_key) ||
      !dbus_message_iter_open_container(&option, DBUS_TYPE_VARIANT, "s", &variant) ||
      !dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &restore_val) ||
      !dbus_message_iter_close_container(&option, &variant) ||
      !dbus_message_iter_close_container(&options, &option)) {
      cleanup_resources(reply, conn, msg, &error);
      return -1;
    }
  }

  if (!dbus_message_iter_close_container(&args, &options)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  // Send SelectSources without blocking - this triggers the user dialog
  if (!dbus_connection_send(conn, msg, NULL)) {
    printf("Failed to send SelectSources message\n");
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }
  dbus_connection_flush(conn);

  dbus_message_unref(msg);
  msg = NULL;

#ifdef MD_SCR_DEBUG_PRINTS
  printf("Waiting for user to select sources (monitor selection dialog)...\n");
#endif

  // Wait for the user to complete source selection
  timeout = 60000; // 60 seconds for user interaction
  while (!portal_state.select_sources_done && !portal_state.failed && timeout > 0) {
    dbus_connection_read_write_dispatch(conn, 100);
    timeout -= 100;
    usleep(100000);
  }

  if (!portal_state.select_sources_done || portal_state.failed) {
    printf("SelectSources failed or timed out\n");
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  // Step 3: Start screen capture
#ifdef MD_SCR_DEBUG_PRINTS
  printf("Step 3: Starting screen capture...\n");
#endif

  msg = dbus_message_new_method_call("org.freedesktop.portal.Desktop",
    "/org/freedesktop/portal/desktop",
    "org.freedesktop.portal.ScreenCast",
    "Start");
  if (!msg) {
    printf("Failed to create Start message\n");
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  dbus_message_iter_init_append(msg, &args);

  if (!dbus_message_iter_append_basic(&args, DBUS_TYPE_OBJECT_PATH, &session_handle_ptr)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  const char* parent_window = "";
  if (!dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &parent_window)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  if (!dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &options)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  const char* start_token_ptr = start_token;
  if (!dbus_message_iter_open_container(&options, DBUS_TYPE_DICT_ENTRY, NULL, &option) ||
    !dbus_message_iter_append_basic(&option, DBUS_TYPE_STRING, &handle_token_key) ||
    !dbus_message_iter_open_container(&option, DBUS_TYPE_VARIANT, "s", &variant) ||
    !dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &start_token_ptr) ||
    !dbus_message_iter_close_container(&option, &variant) ||
    !dbus_message_iter_close_container(&options, &option)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  if (!dbus_message_iter_close_container(&args, &options)) {
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  reply = dbus_connection_send_with_reply_and_block(conn, msg, -1, &error);
  if (dbus_error_is_set(&error)) {
    printf("Start error: %s\n", error.message);
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  if (reply) {
    dbus_message_unref(reply);
    reply = NULL;
  }
  dbus_message_unref(msg);
  msg = NULL;

#ifdef MD_SCR_DEBUG_PRINTS
  printf("Waiting for Start response...\n");
#endif

  // Start answers when the user has picked in the share dialog: give them time, 15 s ran out while they chose
  timeout = 180000;
  while (!portal_state.start_done && !portal_state.failed && !MD_SCR_portal_cancel && timeout > 0) {
    dbus_connection_read_write_dispatch(conn, 100);
    timeout -= 100;
    usleep(100000);
  }

  if (!portal_state.start_done || portal_state.failed) {
    printf(portal_state.failed ? "Start failed or the share dialog was cancelled\n" :
      MD_SCR_portal_cancel ? "Start given up: the share was stopped\n" : "Start timed out: nothing was picked in the share dialog\n");
    portal_close_session(conn);
    cleanup_resources(reply, conn, msg, &error);
    return -1;
  }

  if (portal_state.session_handle) {
    scr->portal_session_handle = strdup(portal_state.session_handle);
  }
  scr->portal_source_id = portal_state.source_id;
  result = 0;

#ifdef MD_SCR_DEBUG_PRINTS
  printf("Portal setup completed successfully. Source ID: %u\n", scr->portal_source_id);
#endif

  cleanup_resources(reply, conn, msg, &error);
  return result;
}

// Universal PipeWire implementation - works for both GNOME, COSMIC and SWAY
// GPU frame formats and giving up on them, defined further down
static uint32_t md_scr_gnome_formats(pipewire_ctx_t* ctx, struct spa_pod_builder* b, const struct spa_pod** params);
static void md_scr_stop_dmabuf(pipewire_ctx_t* ctx, const char* why);

static void on_stream_param_changed(void* data, uint32_t id, const struct spa_pod* param) {
  pipewire_ctx_t* ctx = (pipewire_ctx_t*)data;
  
#ifdef MD_SCR_DEBUG_PRINTS
  printf("*** FORMAT NEGOTIATION *** Stream param changed, id: %u, param: %p\n", id, param);
#endif
  
  if (param == NULL) {
#ifdef MD_SCR_DEBUG_PRINTS
    printf("WARNING: param is NULL - ignoring\n");
#endif
    return;
  }
  
  if (id != SPA_PARAM_Format) {
#ifdef MD_SCR_DEBUG_PRINTS
    printf("Ignoring non-format param, id: %u (SPA_PARAM_Format=%u)\n", id, SPA_PARAM_Format);
#endif
    return;
  }

  struct spa_video_info format;
  if (spa_format_parse(param, &format.media_type, &format.media_subtype) < 0) {
#ifdef MD_SCR_DEBUG_PRINTS
    printf("ERROR: Failed to parse format\n");
#endif
    return;
  }

  if (format.media_type != SPA_MEDIA_TYPE_video ||
    format.media_subtype != SPA_MEDIA_SUBTYPE_raw) {
#ifdef MD_SCR_DEBUG_PRINTS
    printf("ERROR: Invalid media type/subtype: %u/%u\n", format.media_type, format.media_subtype);
#endif
    return;
  }

  if (spa_format_video_raw_parse(param, &format.info.raw) < 0) {
#ifdef MD_SCR_DEBUG_PRINTS
    printf("ERROR: Failed to parse video format\n");
#endif
    return;
  }

  // a GPU buffer when the agreed format has a layout (modifier). GNOME leaves DONT_FIXATE on a list it can use: the
  // first of it is picked and asked for alone, the next call has the final format
  const struct spa_pod_prop* modifier_prop = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier);
  if (modifier_prop && !ctx->dmabuf_off && ctx->n_modifiers > 0) {
    if (modifier_prop->flags & SPA_POD_PROP_FLAG_DONT_FIXATE) {
      uint32_t n_values = 0, choice = 0;
      const struct spa_pod* values = spa_pod_get_values(&modifier_prop->value, &n_values, &choice);
      if (values && values->type == SPA_TYPE_Long && n_values > 0) {
        const int64_t* list = (const int64_t*)SPA_POD_BODY_CONST(values);
        // a choice's first value is its default, the list starts after it
        ctx->fixed_modifier = (uint64_t)list[n_values > 1 ? 1 : 0];
        ctx->fixed = 1;
        const struct spa_pod* params[4];
        uint8_t buffer[8192];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        uint32_t n = md_scr_gnome_formats(ctx, &b, params);
        pw_stream_update_params(ctx->stream, params, n);
        return;
      }
    }
  }

  ctx->width = format.info.raw.size.width;
  ctx->height = format.info.raw.size.height;
  ctx->stride = SPA_ROUND_UP_N(format.info.raw.size.width * 4, 4);
  ctx->frame_size = ctx->stride * ctx->height;
  ctx->format = format.info.raw.format;

#ifdef MD_SCR_DEBUG_PRINTS
  const char* format_name = "Unknown";
  switch (format.info.raw.format) {
  case SPA_VIDEO_FORMAT_BGRA:
    format_name = "BGRA";
    break;
  case SPA_VIDEO_FORMAT_BGRx:
    format_name = "BGRx";
    break;
  case SPA_VIDEO_FORMAT_RGBA:
    format_name = "RGBA";
    break;
  case SPA_VIDEO_FORMAT_RGBx:
    format_name = "RGBx";
    break;
  case SPA_VIDEO_FORMAT_ARGB:
    format_name = "ARGB";
    break;
  case SPA_VIDEO_FORMAT_xRGB:
    format_name = "xRGB";
    break;
  }
  printf("*** SUCCESS *** PipeWire format: %dx%d, stride: %d, format: %s (%d)\n",
    ctx->width, ctx->height, ctx->stride, format_name, format.info.raw.format);
#endif
  // what the compositor agreed to: GNOME sends a frame at most every 1/max_framerate
  printf("PipeWire frame rate: %u/%u, max %u/%u\n",
    format.info.raw.framerate.num, format.info.raw.framerate.denom,
    format.info.raw.max_framerate.num, format.info.raw.max_framerate.denom);

  if (MD_SCR_dmabuf_reader.reset) {
    MD_SCR_dmabuf_reader.reset();
  }
  ctx->dmabuf = modifier_prop && !ctx->dmabuf_off && ctx->n_modifiers > 0;
  ctx->modifier = ctx->dmabuf ? format.info.raw.modifier : DRM_FORMAT_MOD_INVALID;
  ctx->dmabuf_failures = 0;
  ctx->dmabuf_empty_reads = 0;
  if (ctx->dmabuf || (ctx->is_gnome && ctx->n_modifiers > 0)) {
    // GPU buffers for a GPU format, without this GNOME sends memory ones. Memory ones again after giving up on GPU
    // frames (the GPU kind asked for before stays otherwise)
    uint8_t buffer[256];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    int types = ctx->dmabuf ? (1 << SPA_DATA_DmaBuf) : ((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr));
    const struct spa_pod* buffers = (const struct spa_pod*)spa_pod_builder_add_object(&b,
      SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
      SPA_PARAM_BUFFERS_dataType, SPA_POD_Int(types));
    pw_stream_update_params(ctx->stream, &buffers, 1);
    if (ctx->dmabuf) {
      printf("capture: the desktop sends GPU frames (DMA-BUF, layout 0x%llx)\n", (unsigned long long)ctx->modifier);
    }
  }

  if (ctx->frame_data) {
    free(ctx->frame_data);
  }
  // a frame of the old size not read yet is gone with its buffer
  ctx->frame_ready = 0;
  ctx->frame_data = (uint8_t*)malloc(ctx->frame_size);
  if (!ctx->frame_data) {
    ctx->capture_failed = 1;
    return;
  }
}

static void on_stream_process(void* data) {
  pipewire_ctx_t* ctx = (pipewire_ctx_t*)data;
  struct pw_buffer* b;
  struct spa_buffer* buf;

#ifdef MD_SCR_DEBUG_PRINTS
  static int process_count = 0;
  process_count++;
  if (process_count <= 10) {
    printf("on_stream_process called #%d\n", process_count);
  }
#endif

  if ((b = pw_stream_dequeue_buffer(ctx->stream)) == NULL) {
#ifdef MD_SCR_DEBUG_PRINTS
    if (process_count <= 10) {
      printf("  No buffer available\n");
    }
#endif
    return;
  }

  buf = b->buffer;
  
  if (buf->n_datas == 0) {
#ifdef MD_SCR_DEBUG_PRINTS
    if (process_count <= 10) {
      printf("  No data planes in buffer\n");
    }
#endif
    pw_stream_queue_buffer(ctx->stream, b);
    return;
  }

  void* data_ptr = buf->datas[0].data;
  uint32_t chunk_size = buf->datas[0].chunk ? buf->datas[0].chunk->size : 0;
  uint32_t max_size = buf->datas[0].maxsize;
  
#ifdef MD_SCR_DEBUG_PRINTS
  if (process_count <= 10) {
    printf("  Buffer details:\n");
    printf("    n_datas: %u\n", buf->n_datas);
    printf("    data[0].data: %p\n", data_ptr);
    printf("    data[0].chunk: %p\n", (void*)buf->datas[0].chunk);
    printf("    chunk_size: %u\n", chunk_size);
    printf("    maxsize: %u\n", max_size);
    printf("    type: %u\n", buf->datas[0].type);
    printf("    fd: %d\n", buf->datas[0].fd);
    printf("    flags: 0x%x\n", buf->datas[0].flags);
    if (buf->datas[0].chunk) {
      printf("    chunk->offset: %u\n", buf->datas[0].chunk->offset);
      printf("    chunk->stride: %d\n", buf->datas[0].chunk->stride);
    }
  }
#endif

  // A buffer without a picture: GNOME sends them when only the pointer moved or nothing changed (more often with no
  // frame-rate limit). Copying it as a whole frame gave a black (all zero) one, the encoder took it as the newest
  // and the stream flickered. It goes back to the compositor, and the read waits for the next real frame
  if (buf->datas[0].chunk && (chunk_size == 0 || (buf->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED))) {
    pw_stream_queue_buffer(ctx->stream, b);
    return;
  }

  // GPU frame: read by the program's reader (Vulkan) on this thread, GNOME only blits into it
  if (ctx->dmabuf && buf->datas[0].type == SPA_DATA_DmaBuf) {
    int ok = 0;
    if (ctx->frame_data && MD_SCR_dmabuf_reader.read && buf->datas[0].fd >= 0) {
      uint32_t offset = buf->datas[0].chunk ? buf->datas[0].chunk->offset : 0;
      int32_t stride = buf->datas[0].chunk ? buf->datas[0].chunk->stride : 0;
      if (stride <= 0) {
        stride = (int32_t)(ctx->width * 4);
      }
      ok = MD_SCR_dmabuf_reader.read((int)buf->datas[0].fd, offset, (uint32_t)stride, ctx->modifier, ctx->width,
        ctx->height, ctx->frame_data, ctx->stride);
    }
    if (ok) {
      if (ctx->dmabuf_frames == 0) {
        printf("capture: reading GPU frames works, the desktop no longer copies them into memory\n");
      }
      ctx->dmabuf_frames++;
      ctx->dmabuf_failures = 0;
      ctx->frame_ready = 1;
    }
    else if (++ctx->dmabuf_failures >= 3) {
      md_scr_stop_dmabuf(ctx, "the frames could not be read");
    }
    pw_stream_queue_buffer(ctx->stream, b);
    return;
  }

  // Primary path: Direct mapped data (works on GNOME)
  if (data_ptr != NULL) {
    size_t copy_size = chunk_size;
    if (copy_size == 0) {
      copy_size = max_size;
    }
    
    if (ctx->frame_size > 0 && copy_size > ctx->frame_size) {
      copy_size = ctx->frame_size;
    }

#ifdef MD_SCR_DEBUG_PRINTS
    if (process_count <= 10) {
      printf("  Using PipeWire-mapped data, copy_size=%zu\n", copy_size);
    }
#endif

    if (ctx->frame_data && copy_size > 0) {
      memcpy(ctx->frame_data, data_ptr, copy_size);
      ctx->frame_ready = 1;
#ifdef MD_SCR_DEBUG_PRINTS
      if (process_count <= 10) {
        printf("  SUCCESS: Frame copied (%zu bytes), frame_ready=1\n", copy_size);
        uint8_t* bytes = (uint8_t*)ctx->frame_data;
        printf("  First 16 bytes: ");
        for (int i = 0; i < 16 && i < copy_size; i++) {
          printf("%02x ", bytes[i]);
        }
        printf("\n");
      }
#endif
    }
    
    pw_stream_queue_buffer(ctx->stream, b);
    return;
  }

  // Secondary path: Handle DMA/MemFd buffers (COSMIC issue)
  if (buf->datas[0].type == SPA_DATA_DmaBuf || buf->datas[0].type == SPA_DATA_MemFd) {
#ifdef MD_SCR_DEBUG_PRINTS
    if (process_count <= 10) {
      printf("  Detected DMA/MemFd buffer (type=%u)\n", buf->datas[0].type);
      printf("  COSMIC portal known issue: DMA buffers not properly exposed to clients\n");
      printf("  This is a limitation of the current COSMIC desktop portal implementation\n");
    }
#endif
  }

  // Manual mmap attempt (fallback for COSMIC)
  if (buf->datas[0].fd >= 0 && chunk_size > 0) {
#ifdef MD_SCR_DEBUG_PRINTS
    if (process_count <= 5) {  // Reduce spam
      printf("  Attempting manual mmap of fd %d, size %u\n", buf->datas[0].fd, chunk_size);
    }
#endif
    
    uint32_t offset = buf->datas[0].chunk ? buf->datas[0].chunk->offset : 0;
    size_t map_size = chunk_size;
    
    void* mapped = mmap(NULL, map_size, PROT_READ, MAP_SHARED, buf->datas[0].fd, offset);
    if (mapped != MAP_FAILED) {
#ifdef MD_SCR_DEBUG_PRINTS
      if (process_count <= 5) {
        printf("  Manual mmap SUCCESS at %p (offset=%u)\n", mapped, offset);
      }
#endif
      
      if (ctx->frame_data) {
        size_t copy_size = chunk_size;
        if (copy_size > ctx->frame_size) {
          copy_size = ctx->frame_size;
        }
        memcpy(ctx->frame_data, mapped, copy_size);
        ctx->frame_ready = 1;
        
#ifdef MD_SCR_DEBUG_PRINTS
        if (process_count <= 5) {
          printf("  SUCCESS: Manual mmap frame copied (%zu bytes)\n", copy_size);
          uint8_t* bytes = (uint8_t*)ctx->frame_data;
          printf("  First 16 bytes: ");
          for (int i = 0; i < 16 && i < copy_size; i++) {
            printf("%02x ", bytes[i]);
          }
          printf("\n");
        }
#endif
      }
      
      munmap(mapped, map_size);
      pw_stream_queue_buffer(ctx->stream, b);
      return;
    }
  }

#ifdef MD_SCR_DEBUG_PRINTS
  if (process_count <= 5) {
    printf("  No accessible buffer data - COSMIC portal limitation\n");
  }
#endif

  pw_stream_queue_buffer(ctx->stream, b);
}

static void on_stream_state_changed(void* data, enum pw_stream_state old,
  enum pw_stream_state state, const char* error) {
  pipewire_ctx_t* ctx = (pipewire_ctx_t*)data;
#ifdef MD_SCR_DEBUG_PRINTS
  printf("PipeWire stream state: %s\n", pw_stream_state_as_string(state));
  if (state == PW_STREAM_STATE_ERROR && error) {
    printf("PipeWire stream error: %s\n", error);
  }
#endif
  switch (state) {
  case PW_STREAM_STATE_ERROR:
    ctx->capture_failed = 1;
    break;
  case PW_STREAM_STATE_UNCONNECTED:
    // Only fail if we were previously connected/streaming
    if (old == PW_STREAM_STATE_STREAMING || old == PW_STREAM_STATE_PAUSED) {
      ctx->capture_failed = 1;
    }
    break;
  case PW_STREAM_STATE_STREAMING:
    ctx->connected = 1;
    break;
  default:
    break;
  }
}

static const struct pw_stream_events stream_events = {
  PW_VERSION_STREAM_EVENTS,
  .param_changed = on_stream_param_changed,
  .process = on_stream_process,
  .state_changed = on_stream_state_changed,
};

// Desktop environment detection
static const char* detect_desktop_environment() {
  const char* desktop = getenv("XDG_CURRENT_DESKTOP");
  if (desktop) {
    if (strcasestr(desktop, "gnome")) return "GNOME";
    if (strcasestr(desktop, "kde")) return "KDE";
    if (strcasestr(desktop, "cosmic")) return "COSMIC";
    if (strcasestr(desktop, "sway")) return "Sway";
    if (strcasestr(desktop, "hyprland")) return "Hyprland";
  }

  const char* gdm_session = getenv("GDMSESSION");
  if (gdm_session) {
    if (strcasestr(gdm_session, "gnome")) return "GNOME";
    if (strcasestr(gdm_session, "cosmic")) return "COSMIC";
  }

  return "Unknown";
}

// One format GNOME may pick. GNOME sends a frame only when 1/maxFramerate has passed since the last one, and offers
// 0..60 (GNOME 50). 60 lets only some paints through: every second at 100 Hz (50 fps), every third at 160 Hz (53 fps).
// 0 is no limit, every paint comes and the encoder takes the newest. That one is asked for first; a compositor that
// doesn't offer 0 takes the one up to 240. gpu: in a GPU buffer, in one of the reader's layouts
static const struct spa_pod* md_scr_gnome_format(pipewire_ctx_t* ctx, struct spa_pod_builder* b, int gpu, int no_limit) {
  struct spa_rectangle def_size = SPA_RECTANGLE(320, 240);
  struct spa_rectangle min_size = SPA_RECTANGLE(1, 1);
  struct spa_rectangle max_size = SPA_RECTANGLE(8192, 8192);
  struct spa_fraction def_fps = SPA_FRACTION(25, 1);
  struct spa_fraction min_fps = SPA_FRACTION(0, 1);
  struct spa_fraction max_fps = SPA_FRACTION(1000, 1);
  struct spa_fraction unlimited = SPA_FRACTION(0, 1);
  struct spa_fraction max_rate = SPA_FRACTION(240, 1);
  struct spa_fraction min_rate = SPA_FRACTION(1, 1);

  struct spa_pod_frame f[2];
  spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
  spa_pod_builder_add(b,
    SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
    SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
    0);
  if (gpu) {
    // the reader imports B8G8R8A8: BGRx and BGRA only
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(3,
      SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA), 0);
  }
  else {
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(3,
      SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_RGBx), 0);
  }
  spa_pod_builder_add(b,
    SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
    SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps),
    0);
  if (no_limit) {
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_Fraction(&unlimited), 0);
  }
  else {
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&max_rate, &min_rate, &max_rate), 0);
  }
  if (gpu) {
    // a list for GNOME to pick from (it says which with DONT_FIXATE kept), then the picked one alone
    spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier,
      SPA_POD_PROP_FLAG_MANDATORY | (ctx->fixed ? 0 : SPA_POD_PROP_FLAG_DONT_FIXATE));
    if (ctx->fixed) {
      spa_pod_builder_long(b, (int64_t)ctx->fixed_modifier);
    }
    else {
      spa_pod_builder_push_choice(b, &f[1], SPA_CHOICE_Enum, 0);
      spa_pod_builder_long(b, (int64_t)ctx->modifiers[0]);
      for (int i = 0; i < ctx->n_modifiers; ++i) {
        spa_pod_builder_long(b, (int64_t)ctx->modifiers[i]);
      }
      spa_pod_builder_pop(b, &f[1]);
    }
  }
  return (const struct spa_pod*)spa_pod_builder_pop(b, &f[0]);
}

// GPU buffers first while they are still wanted, memory after them
static uint32_t md_scr_gnome_formats(pipewire_ctx_t* ctx, struct spa_pod_builder* b, const struct spa_pod** params) {
  uint32_t n = 0;
  int gpu = !ctx->dmabuf_off && ctx->n_modifiers > 0;
  for (int pass = gpu ? 0 : 1; pass < 2; ++pass) {
    params[n++] = md_scr_gnome_format(ctx, b, pass == 0, 1);
    params[n++] = md_scr_gnome_format(ctx, b, pass == 0, 0);
  }
  return n;
}

// GPU frames did not work out: the formats are offered again without them, and frames come through memory
static void md_scr_stop_dmabuf(pipewire_ctx_t* ctx, const char* why) {
  if (ctx->dmabuf_off) {
    return;
  }
  printf("capture: GPU frames from the desktop stopped (%s), copying through memory instead\n", why);
  ctx->dmabuf_off = 1;
  ctx->renegotiate = 1;
}

static int pipewire_init_stream(pipewire_ctx_t* ctx, uint32_t node_id) {
  if (!ctx) return -1;

  // Detect desktop environment for optimal approach
  const char* desktop = getenv("XDG_CURRENT_DESKTOP");
  int is_gnome = (desktop && strcasestr(desktop, "gnome"));
  int is_cosmic = (desktop && strcasestr(desktop, "cosmic"));

#ifdef MD_SCR_DEBUG_PRINTS
  printf("Initializing PipeWire stream for node %u\n", node_id);
  printf("Desktop detection: %s (is_gnome=%d, is_cosmic=%d)\n", 
         desktop ? desktop : "unknown", is_gnome, is_cosmic);
#endif

  pw_init(NULL, NULL);

  ctx->loop = pw_loop_new(NULL);
  if (!ctx->loop) {
    printf("Failed to create PipeWire loop\n");
    return -1;
  }

  ctx->context = pw_context_new(ctx->loop, NULL, 0);
  if (!ctx->context) {
    printf("Failed to create PipeWire context\n");
    pw_loop_destroy(ctx->loop);
    return -1;
  }

  ctx->core = pw_context_connect(ctx->context, NULL, 0);
  if (!ctx->core) {
    printf("Failed to connect to PipeWire\n");
    pw_context_destroy(ctx->context);
    pw_loop_destroy(ctx->loop);
    return -1;
  }

  // Create stream properties
  struct pw_properties* props = pw_properties_new(
    PW_KEY_MEDIA_TYPE, "Video",
    PW_KEY_MEDIA_CATEGORY, "Capture",
    PW_KEY_MEDIA_ROLE, "Screen",
    NULL);

  // Always use pw_stream_new_simple for universal compatibility
#ifdef MD_SCR_DEBUG_PRINTS
  printf("Using pw_stream_new_simple for universal compatibility\n");
#endif
  ctx->stream = pw_stream_new_simple(
    ctx->loop,
    "screen-capture",
    props,
    &stream_events,
    ctx);

  if (!ctx->stream) {
    printf("Failed to create PipeWire stream\n");
    pw_core_disconnect(ctx->core);
    pw_context_destroy(ctx->context);
    pw_loop_destroy(ctx->loop);
    return -1;
  }

  // Build format parameters based on desktop environment
  // GNOME gets two formats to choose from, the first it can take is used
  // GNOME: GPU buffer formats first when wanted, then memory ones (md_scr_gnome_formats)
  const struct spa_pod* params[4];
  uint32_t n_params = 1;
  uint8_t buffer[8192];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));

  if (is_gnome) {
    // GPU frames when the program can read them (MD_SCR_dmabuf_reader), memory frames otherwise and as the fallback
    ctx->is_gnome = 1;
    if (MD_SCR_dmabuf_reader.modifiers && MD_SCR_dmabuf_reader.read) {
      ctx->n_modifiers = MD_SCR_dmabuf_reader.modifiers(ctx->modifiers, 32);
      if (ctx->n_modifiers < 0) {
        ctx->n_modifiers = 0;
      }
    }
    n_params = md_scr_gnome_formats(ctx, &b, params);
  } else {
    // Use flexible parameters for COSMIC and others
#ifdef MD_SCR_DEBUG_PRINTS
    printf("Building flexible format parameters...\n");
#endif
    
    struct spa_rectangle min_size = SPA_RECTANGLE(1, 1);
    struct spa_rectangle max_size = SPA_RECTANGLE(16384, 16384);
    struct spa_fraction min_fps = SPA_FRACTION(0, 1);
    struct spa_fraction max_fps = SPA_FRACTION(1000, 1);

    params[0] = (const struct spa_pod*)spa_pod_builder_add_object(&b,
      SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
      SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
      SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
      SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(8,
        SPA_VIDEO_FORMAT_BGRA,
        SPA_VIDEO_FORMAT_BGRx,
        SPA_VIDEO_FORMAT_RGBA,
        SPA_VIDEO_FORMAT_RGBx,
        SPA_VIDEO_FORMAT_ARGB,
        SPA_VIDEO_FORMAT_xRGB,
        SPA_VIDEO_FORMAT_ABGR,
        SPA_VIDEO_FORMAT_xBGR),
      SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(
        &min_size, &min_size, &max_size),
      SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(
        &min_fps, &min_fps, &max_fps));
  }

  // Choose connection flags based on desktop
  pw_stream_flags flags = PW_STREAM_FLAG_AUTOCONNECT;
  if (is_gnome) {
    flags = (pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS);
#ifdef MD_SCR_DEBUG_PRINTS
    printf("Using GNOME flags: AUTOCONNECT | MAP_BUFFERS\n");
#endif
  } else {
    // For COSMIC, try with RT_PROCESS first, fallback without MAP_BUFFERS if needed
    flags = (pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | 
                              PW_STREAM_FLAG_MAP_BUFFERS |
                              PW_STREAM_FLAG_RT_PROCESS);
#ifdef MD_SCR_DEBUG_PRINTS
    printf("Using COSMIC flags: AUTOCONNECT | MAP_BUFFERS | RT_PROCESS\n");
#endif
  }

  if (pw_stream_connect(ctx->stream, PW_DIRECTION_INPUT, node_id, flags, params, n_params) < 0) {
    printf("Failed to connect PipeWire stream to node %u\n", node_id);
    
    // For non-GNOME systems, try alternative connection without MAP_BUFFERS flag
    if (!is_gnome) {
      printf("Retrying without MAP_BUFFERS flag...\n");
      if (pw_stream_connect(ctx->stream,
          PW_DIRECTION_INPUT,
          node_id,
          (pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT),
          params, 1) < 0) {
        printf("Alternative connection also failed\n");
        pw_stream_destroy(ctx->stream);
        pw_core_disconnect(ctx->core);
        pw_context_destroy(ctx->context);
        pw_loop_destroy(ctx->loop);
        return -1;
      }
    } else {
      pw_stream_destroy(ctx->stream);
      pw_core_disconnect(ctx->core);
      pw_context_destroy(ctx->context);
      pw_loop_destroy(ctx->loop);
      return -1;
    }
  }

#ifdef MD_SCR_DEBUG_PRINTS
  printf("PipeWire stream connection initiated\n");
#endif

  return 0;
}

static void pipewire_cleanup(pipewire_ctx_t* ctx) {
  if (MD_SCR_dmabuf_reader.reset) {
    MD_SCR_dmabuf_reader.reset();
  }
  if (!ctx) return;

  if (ctx->frame_data) {
    free(ctx->frame_data);
    ctx->frame_data = NULL;
  }

  if (ctx->stream) {
    pw_stream_destroy(ctx->stream);
    ctx->stream = NULL;
  }

  if (ctx->core) {
    pw_core_disconnect(ctx->core);
    ctx->core = NULL;
  }

  if (ctx->context) {
    pw_context_destroy(ctx->context);
    ctx->context = NULL;
  }

  if (ctx->loop) {
    pw_loop_destroy(ctx->loop);
    ctx->loop = NULL;
  }

  pw_deinit();
}

int32_t MD_SCR_Get_Resolution(MD_SCR_Resolution_t* Resolution) {
  if (!Resolution) return -1;

  // This is a fallback - actual resolution will be set during capture setup
  Resolution->x = 0;
  Resolution->y = 0;

  return 0;
}

int32_t MD_SCR_open(MD_SCR_t* scr) {
  if (!scr) return -1;

#ifdef MD_SCR_DEBUG_PRINTS
  printf("MD_SCR_open called\n");
#endif

  memset(scr, 0, sizeof(MD_SCR_t));

  // Determine the best method based on environment
  const char* wayland_display = getenv("WAYLAND_DISPLAY");
  const char* xdg_session_type = getenv("XDG_SESSION_TYPE");
  const char* desktop = getenv("XDG_CURRENT_DESKTOP");

  if (wayland_display || (xdg_session_type && strcmp(xdg_session_type, "wayland") == 0)) {
    scr->method = MD_SCR_METHOD_PORTAL_PIPEWIRE;

    // Apply COSMIC-specific workarounds
    if (desktop && strstr(desktop, "cosmic")) {
#ifdef MD_SCR_DEBUG_PRINTS
      printf("COSMIC detected - applying compatibility settings\n");
#endif
      setenv("COSMIC_PORTAL_FORCE_SOFTWARE", "1", 0);  // Don't override if already set
      setenv("PIPEWIRE_LATENCY", "512/48000", 0);
      setenv("PIPEWIRE_RATE", "48000", 0);
    }

    // Allocate PipeWire context
    scr->pw_ctx = (pipewire_ctx_t*)calloc(1, sizeof(pipewire_ctx_t));
    if (!scr->pw_ctx) {
      return -1;
    }

#ifdef MD_SCR_DEBUG_PRINTS
    printf("Using Portal + PipeWire method\n");
#endif

    // Request screen share through portal
    if (portal_request_screenshare(scr) != 0) {
      printf("Portal screen share request failed\n");
      free(scr->pw_ctx);
      scr->pw_ctx = NULL;
      return -1;
    }

#ifdef MD_SCR_DEBUG_PRINTS
    printf("Portal setup completed, waiting briefly for node preparation...\n");
    printf("Giving portal 1000ms to set up PipeWire node (%s)...\n", desktop ? desktop : "unknown");
#endif

    // Give the portal time to set up the node
    usleep(1000000); // 1 second wait

    // Initialize PipeWire stream
    if (pipewire_init_stream(scr->pw_ctx, scr->portal_source_id) != 0) {
      printf("Failed to initialize PipeWire stream\n");
      if (scr->portal_session_handle) {
        free(scr->portal_session_handle);
      }
      free(scr->pw_ctx);
      return -1;
    }

    // Wait for stream to be ready - desktop specific timeouts
    int is_gnome = (desktop && strcasestr(desktop, "gnome"));
    int is_cosmic = (desktop && strstr(desktop, "cosmic"));
    int timeout = is_gnome ? 10000 : 5000; // GNOME needs more time
    
#ifdef MD_SCR_DEBUG_PRINTS
    printf("Waiting for stream connection (timeout=%dms for %s)...\n", 
           timeout, desktop ? desktop : "unknown");
#endif

    while (!scr->pw_ctx->connected && !scr->pw_ctx->capture_failed && timeout > 0) {
      pw_loop_iterate(scr->pw_ctx->loop, 100);
      timeout -= 100;
      
      // Check if format was negotiated (width > 0)
      if (scr->pw_ctx->connected && scr->pw_ctx->width > 0) {
        break;
      }
    }

    if (scr->pw_ctx->capture_failed || !scr->pw_ctx->connected) {
      printf("PipeWire stream failed to connect\n");
      pipewire_cleanup(scr->pw_ctx);
      free(scr->pw_ctx);
      if (scr->portal_session_handle) {
        free(scr->portal_session_handle);
      }
      return -1;
    }

    // Wait a bit more for format negotiation if needed
    if (scr->pw_ctx->width == 0) {
      timeout = 2000; // Additional 2 seconds for format
#ifdef MD_SCR_DEBUG_PRINTS
      printf("Waiting additional time for format negotiation...\n");
#endif
      while (scr->pw_ctx->width == 0 && timeout > 0) {
        pw_loop_iterate(scr->pw_ctx->loop, 100);
        timeout -= 100;
      }
    }

    if (scr->pw_ctx->width == 0) {
      printf("Format negotiation failed - no width/height received\n");
      pipewire_cleanup(scr->pw_ctx);
      free(scr->pw_ctx);
      if (scr->portal_session_handle) {
        free(scr->portal_session_handle);
      }
      return -1;
    }

    // Set geometry from PipeWire stream
    scr->Geometry.Resolution.x = scr->pw_ctx->width;
    scr->Geometry.Resolution.y = scr->pw_ctx->height;
    scr->Geometry.LineSize = scr->pw_ctx->stride;

#ifdef MD_SCR_DEBUG_PRINTS
    printf("Screen capture initialized: %dx%d, stride=%u\n",
           scr->Geometry.Resolution.x, scr->Geometry.Resolution.y, scr->Geometry.LineSize);
#endif

    // For COSMIC, give extra time for buffers to become available
    if (is_cosmic) {
#ifdef MD_SCR_DEBUG_PRINTS
      printf("COSMIC: Waiting extra time for buffer stability...\n");
#endif
      usleep(2000000); // 2 seconds extra wait for COSMIC
      
      // Try to flush any pending buffers
      for (int i = 0; i < 10; i++) {
        pw_loop_iterate(scr->pw_ctx->loop, 100);
      }
    }
  }
  else {
    return -1;
  }

  return 0;
}

void MD_SCR_close(MD_SCR_t* scr) {
  if (!scr) return;

  if (scr->method == MD_SCR_METHOD_PORTAL_PIPEWIRE && scr->pw_ctx) {
    pipewire_cleanup(scr->pw_ctx);
    free(scr->pw_ctx);
    scr->pw_ctx = NULL;
  }

  if (scr->method == MD_SCR_METHOD_WLR_SCREENCOPY && scr->wl_ctx) {
    // Cleanup Wayland resources
    if (scr->wl_ctx->buffer) {
      wl_buffer_destroy(scr->wl_ctx->buffer);
    }
    if (scr->wl_ctx->shm_data && scr->wl_ctx->shm_data != MAP_FAILED) {
      munmap(scr->wl_ctx->shm_data, scr->wl_ctx->shm_size);
    }
    if (scr->wl_ctx->shm_fd >= 0) {
      close(scr->wl_ctx->shm_fd);
    }
    if (scr->wl_ctx->frame) {
      zwlr_screencopy_frame_v1_destroy(scr->wl_ctx->frame);
    }
    if (scr->wl_ctx->xdg_output) {
      zxdg_output_v1_destroy(scr->wl_ctx->xdg_output);
    }
    if (scr->wl_ctx->output_manager) {
      zxdg_output_manager_v1_destroy(scr->wl_ctx->output_manager);
    }
    if (scr->wl_ctx->screencopy_manager) {
      zwlr_screencopy_manager_v1_destroy(scr->wl_ctx->screencopy_manager);
    }
    if (scr->wl_ctx->shm) {
      wl_shm_destroy(scr->wl_ctx->shm);
    }
    if (scr->wl_ctx->compositor) {
      wl_compositor_destroy(scr->wl_ctx->compositor);
    }
    if (scr->wl_ctx->registry) {
      wl_registry_destroy(scr->wl_ctx->registry);
    }
    if (scr->wl_ctx->display) {
      wl_display_disconnect(scr->wl_ctx->display);
    }
    free(scr->wl_ctx);
    scr->wl_ctx = NULL;
  }

  if (scr->portal_session_handle) {
    free(scr->portal_session_handle);
    scr->portal_session_handle = NULL;
  }

  memset(scr, 0, sizeof(MD_SCR_t));
}

uint8_t* MD_SCR_read(MD_SCR_t* scr) {
  if (!scr) return NULL;

  if (scr->method == MD_SCR_METHOD_PORTAL_PIPEWIRE && scr->pw_ctx) {
    // A frame that came before this read is kept, it is the newest: the first one often comes while MD_SCR_open
    // waits for the stream. Cleared here, it was lost, and GNOME sends the next only when something on the screen
    // changes: a share opened without the dialog (a restore token) stayed black until then. Cleared when handed out

    const char* desktop = getenv("XDG_CURRENT_DESKTOP");
    int is_cosmic = (desktop && strstr(desktop, "cosmic"));

#ifdef MD_SCR_DEBUG_PRINTS
    static int read_attempts = 0;
    read_attempts++;
    if (read_attempts <= 5) {
      printf("MD_SCR_read attempt #%d%s\n", read_attempts, is_cosmic ? " (COSMIC mode)" : "");
    }
#endif

    // GPU frames gave up in a callback: the formats are offered again here, without them
    if (scr->pw_ctx->renegotiate && scr->pw_ctx->stream) {
      scr->pw_ctx->renegotiate = 0;
      scr->pw_ctx->fixed = 0;
      const struct spa_pod* params[4];
      uint8_t buffer[8192];
      struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
      uint32_t n = md_scr_gnome_formats(scr->pw_ctx, &b, params);
      pw_stream_update_params(scr->pw_ctx->stream, params, n);
    }

    int timeout = is_cosmic ? 2000 : 1000; // milliseconds
    int iterations = 0;
    int max_iterations = is_cosmic ? 200 : 100;
    
    while (!scr->pw_ctx->frame_ready && !scr->pw_ctx->capture_failed && timeout > 0 && iterations < max_iterations) {
      int iterate_time = is_cosmic ? 100 : 10;
      int result = pw_loop_iterate(scr->pw_ctx->loop, iterate_time);
      iterations++;
      timeout -= iterate_time;
      
#ifdef MD_SCR_DEBUG_PRINTS
      if (read_attempts <= 3 && iterations % (is_cosmic ? 5 : 10) == 0) {
        printf("  iteration %d, timeout=%d, frame_ready=%d, pw_loop_iterate result=%d\n", 
               iterations, timeout, scr->pw_ctx->frame_ready, result);
      }
#endif
      
      // For COSMIC, try triggering the stream more frequently
      if (is_cosmic && iterations % 10 == 0 && scr->pw_ctx->stream) {
        pw_stream_trigger_process(scr->pw_ctx->stream);
      }
      
      // If we've been waiting a while, try longer iterations
      if (iterations > (is_cosmic ? 20 : 50) && iterations % 20 == 0) {
        pw_loop_iterate(scr->pw_ctx->loop, is_cosmic ? 200 : 50);
      }
    }
    
    if (scr->pw_ctx->capture_failed) {
      printf("PipeWire capture failed during read\n");
      return NULL;
    }

    if (!scr->pw_ctx->frame_ready) {
#ifdef MD_SCR_DEBUG_PRINTS
      if (read_attempts <= 5) {
        printf("No frame ready after %d iterations (timeout=%d)\n", iterations, timeout);
        printf("Stream state: connected=%d, failed=%d\n", 
               scr->pw_ctx->connected, scr->pw_ctx->capture_failed);
        if (is_cosmic) {
          printf("COSMIC limitation: Portal may not be providing accessible buffers\n");
          printf("This is a known issue with COSMIC's current portal implementation\n");
        }
      }
#endif
      
      // Try triggering the stream manually one more time
      if (scr->pw_ctx->stream) {
        pw_stream_trigger_process(scr->pw_ctx->stream);
        int final_attempts = is_cosmic ? 20 : 10;
        for (int i = 0; i < final_attempts && !scr->pw_ctx->frame_ready; i++) {
          pw_loop_iterate(scr->pw_ctx->loop, is_cosmic ? 100 : 10);
        }
      }
      
      if (!scr->pw_ctx->frame_ready) {
        // GPU frames agreed on but none came for 3 reads (about 3 s): memory frames instead
        if (scr->pw_ctx->dmabuf && scr->pw_ctx->dmabuf_frames == 0 && ++scr->pw_ctx->dmabuf_empty_reads >= 3) {
          md_scr_stop_dmabuf(scr->pw_ctx, "no frame came");
        }
        return NULL;
      }
    }

#ifdef MD_SCR_DEBUG_PRINTS
    if (read_attempts <= 3) {
      printf("SUCCESS: Frame ready after %d iterations, frame_data=%p, size=%zu\n", 
             iterations, (void*)scr->pw_ctx->frame_data, scr->pw_ctx->frame_size);
    }
#endif

    scr->pw_ctx->frame_ready = 0;
    return scr->pw_ctx->frame_data;
  }

  if (scr->method == MD_SCR_METHOD_WLR_SCREENCOPY && scr->wl_ctx) {
    printf("WLR screencopy read not fully implemented, implement can be found from older wayland.h\n");
    return NULL;
  }

  return NULL;
}