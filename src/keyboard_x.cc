/*---------------------------------------------------------------------------------------------
 *  Copyright (c) Microsoft Corporation. All rights reserved.
 *  Licensed under the MIT License. See License.txt in the project root for license information.
 *--------------------------------------------------------------------------------------------*/

#include "keymapping.h"
#include "string_conversion.h"
#include "common.h"

#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XKBrules.h>

#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "../deps/chromium/macros.h"
#include "../deps/chromium/x/keysym_to_unicode.h"

#ifdef NATIVE_KEYMAP_WAYLAND
#include "keyboard_wayland.h"
#endif

typedef struct _XDisplay XDisplay;

namespace {

class KeyModifierMaskToXModifierMask {
 public:
  static KeyModifierMaskToXModifierMask& GetInstance() {
    static KeyModifierMaskToXModifierMask instance;
    return instance;
  }

  void Initialize(Display* display) {
    alt_modifier_ = 0;
    meta_modifier_ = 0;
    num_lock_modifier_ = 0;
    mode_switch_modifier_ = 0;
    level3_modifier_ = 0;  // AltGr is often mapped to the level3 modifier
    level5_modifier_ = 0;  // AltGr is mapped to the level5 modifier in the Neo layout family
    effective_group_index_ = 0;

    if (!display) {
      return;
    }

    // See https://www.x.org/releases/X11R7.6/doc/libX11/specs/XKB/xkblib.html#determining_keyboard_state
    XkbStateRec xkb_state;
    XkbGetState(display, XkbUseCoreKbd, &xkb_state);
    effective_group_index_ = xkb_state.group;

    XModifierKeymap* mod_map = XGetModifierMapping(display);
    int max_mod_keys = mod_map->max_keypermod;
    // The modifier map has 8 rows: Shift, Lock, Control and Mod1 to Mod5.
    for (int mod_index = 0; mod_index < 8; ++mod_index) {
      for (int key_index = 0; key_index < max_mod_keys; ++key_index) {
        int key = mod_map->modifiermap[mod_index * max_mod_keys + key_index];
        if (!key) {
          continue;
        }

        int keysym = XkbKeycodeToKeysym(display, key, 0, 0);
        if (!keysym) {
          continue;
        }

        if (keysym == XK_Alt_L || keysym == XK_Alt_R) {
          alt_modifier_ = 1 << mod_index;
        }
        if (keysym == XK_Mode_switch) {
          mode_switch_modifier_ = 1 << mod_index;
        }
        if (keysym == XK_Meta_L || keysym == XK_Super_L || keysym == XK_Meta_R || keysym == XK_Super_R) {
          meta_modifier_ = 1 << mod_index;
        }
        if (keysym == XK_Num_Lock) {
          num_lock_modifier_ = 1 << mod_index;
        }
        if (keysym == XK_ISO_Level3_Shift) {
          level3_modifier_ = 1 << mod_index;
        }
        if (keysym == XK_ISO_Level5_Shift) {
          level5_modifier_ = 1 << mod_index;
        }
      }
    }

    XFreeModifiermap(mod_map);
  }

  // Reads the characters of another group than the active one.
  void SetGroup(int group) {
    effective_group_index_ = group;
  }

  int XStateFromKeyMod(int keyMod) {
    int x_modifier = 0;

    // Ctrl + Alt => AltGr
    if (keyMod & kControlKeyModifierMask && keyMod & kAltKeyModifierMask) {
      x_modifier |= mode_switch_modifier_;//alt_r_modifier;
    } else if (keyMod & kControlKeyModifierMask) {
      x_modifier |= ControlMask;
    } else if (keyMod & kAltKeyModifierMask) {
      x_modifier |= alt_modifier_;
    }

    if (keyMod & kShiftKeyModifierMask) {
      x_modifier |= ShiftMask;
    }

    if (keyMod & kMetaKeyModifierMask) {
      x_modifier |= meta_modifier_;
    }

    if (keyMod & kNumLockKeyModifierMask) {
      x_modifier |= num_lock_modifier_;
    }

    if (keyMod & kLevel3KeyModifierMask) {
      x_modifier |= level3_modifier_;
    }

    if (keyMod & kLevel5KeyModifierMask) {
      x_modifier |= level5_modifier_;
    }

    // See https://www.x.org/releases/X11R7.6/doc/libX11/specs/XKB/xkblib.html#xkb_state_to_core_protocol_state_transformation
    x_modifier |= (effective_group_index_ << 13);

    return x_modifier;
  }

 private:
  KeyModifierMaskToXModifierMask() {
    Initialize(NULL);
  }

  int alt_modifier_;
  int meta_modifier_;
  int num_lock_modifier_;
  int mode_switch_modifier_;
  int level3_modifier_;
  int level5_modifier_;
  int effective_group_index_;

  KeyModifierMaskToXModifierMask(const KeyModifierMaskToXModifierMask&) = delete;
  KeyModifierMaskToXModifierMask& operator=(const KeyModifierMaskToXModifierMask&) = delete;
};

std::string GetStrFromXEvent(const XEvent* xev) {
  const XKeyEvent* xkey = &xev->xkey;
  KeySym keysym = XK_VoidSymbol;
  XLookupString(const_cast<XKeyEvent*>(xkey), NULL, 0, &keysym, NULL);
  uint16_t character = ui::GetUnicodeCharacterFromXKeySym(keysym);

  if (!character)
    return std::string();

  wchar_t value = character;

  return vscode_keyboard::UTF16toUTF8(&value, 1);
}

} // namespace


namespace vscode_keyboard {

bool IsXServerAvailable() {
  Display *display = XOpenDisplay("");
  if (!display) {
    return false;
  }
  XCloseDisplay(display);
  return true;
}

// The backend a getter was asked for: none (the default), the X server or the
// compositor. Throws a TypeError and returns false for anything else.
enum class RequestedBackend { Default, X11, Wayland };

static bool GetRequestedBackend(napi_env env, napi_callback_info info, RequestedBackend *backend) {
  *backend = RequestedBackend::Default;
  size_t argc = 1;
  napi_value argv[1];
  NAPI_CALL_BASE(env, napi_get_cb_info(env, info, &argc, argv, NULL, NULL), false);
  if (argc < 1) {
    return true;
  }
  napi_valuetype type;
  NAPI_CALL_BASE(env, napi_typeof(env, argv[0], &type), false);
  if (type == napi_undefined) {
    return true;
  }
  if (type == napi_string) {
    // Long enough to tell longer strings from the names, which it truncates.
    char value[16];
    size_t length = 0;
    NAPI_CALL_BASE(env, napi_get_value_string_utf8(env, argv[0], value, sizeof(value), &length), false);
    std::string name(value, length);
    if (name == "x11") {
      *backend = RequestedBackend::X11;
      return true;
    }
    if (name == "wayland") {
      *backend = RequestedBackend::Wayland;
      return true;
    }
  }
  napi_throw_type_error(env, NULL, "The keyboard backend must be 'x11', 'wayland' or undefined.");
  return false;
}

#ifndef NATIVE_KEYMAP_WAYLAND
// Whether NATIVE_KEYMAP_BACKEND=wayland asks for the compositor only, which a
// build without the Wayland backend can't read. Read once per process, as the
// build with the Wayland backend does, so the getters and the listener agree.
static bool IsWaylandBackendForced() {
  static const bool forced = [] {
    const char *requested = getenv("NATIVE_KEYMAP_BACKEND");
    return requested && strcmp(requested, "wayland") == 0;
  }();
  return forced;
}
#endif

#define DOM_CODE(usb, evdev, xkb, win, mac, code, id) {usb, xkb, code}
#define DOM_CODE_DECLARATION const KeycodeMapEntry usb_keycode_map[] =
#include "../deps/chromium/dom_code_data.inc"
#undef DOM_CODE
#undef DOM_CODE_DECLARATION

// An object like getKeyMap() returns, with the characters the keys produce in
// the group of `mask_provider`.
static napi_value CreateXKeyMap(napi_env env, Display *display, KeyModifierMaskToXModifierMask *mask_provider) {
  napi_value result;
  NAPI_CALL(env, napi_create_object(env, &result));

  XEvent event;
  memset(&event, 0, sizeof(XEvent));
  XKeyEvent* key_event = &event.xkey;
  key_event->display = display;
  key_event->type = KeyPress;

  size_t cnt = sizeof(usb_keycode_map) / sizeof(usb_keycode_map[0]);

  for (size_t i = 0; i < cnt; ++i) {
    const char *code = usb_keycode_map[i].code;
    int native_keycode = usb_keycode_map[i].native_keycode;

    if (!code || native_keycode <= 0) {
      continue;
    }

    napi_value entry;
    NAPI_CALL(env, napi_create_object(env, &entry));

    key_event->keycode = native_keycode;
    {
      key_event->state = mask_provider->XStateFromKeyMod(0);
      std::string value = GetStrFromXEvent(&event);
      NAPI_CALL(env, napi_set_named_property_string_utf8(env, entry, "value", value.c_str()));
    }

    {
      key_event->state = mask_provider->XStateFromKeyMod(kShiftKeyModifierMask);
      std::string with_shift = GetStrFromXEvent(&event);
      NAPI_CALL(env, napi_set_named_property_string_utf8(env, entry, "withShift", with_shift.c_str()));
    }

    {
      key_event->state = mask_provider->XStateFromKeyMod(kLevel3KeyModifierMask);
      std::string with_alt_gr = GetStrFromXEvent(&event);
      NAPI_CALL(env, napi_set_named_property_string_utf8(env, entry, "withAltGr", with_alt_gr.c_str()));
    }

    {
      key_event->state = mask_provider->XStateFromKeyMod(kShiftKeyModifierMask | kLevel3KeyModifierMask);
      std::string with_shift_alt_gr = GetStrFromXEvent(&event);
      NAPI_CALL(env, napi_set_named_property_string_utf8(env, entry, "withShiftAltGr", with_shift_alt_gr.c_str()));
    }

    {
      // level 5 is important for the Neo layout family
      key_event->state = mask_provider->XStateFromKeyMod(kLevel5KeyModifierMask);
      std::string with_level5 = GetStrFromXEvent(&event);
      NAPI_CALL(env, napi_set_named_property_string_utf8(env, entry, "withLevel5", with_level5.c_str()));
    }

    {
      // level3 + level5 is Level 6 in terms of the Neo layout family. (Shift + level5 has no special meaning.)
      key_event->state = mask_provider->XStateFromKeyMod(kLevel3KeyModifierMask | kLevel5KeyModifierMask);
      std::string with_level3_level5 = GetStrFromXEvent(&event);
      NAPI_CALL(env, napi_set_named_property_string_utf8(env, entry, "withLevel3Level5", with_level3_level5.c_str()));
    }

    NAPI_CALL(env, napi_set_named_property(env, result, code, entry));
  }

  return result;
}

// An object like getCurrentKeyboardLayout() returns, from the rules names of the X server.
static napi_value CreateXKeyboardLayoutInfo(napi_env env, const XkbRF_VarDefsRec &vdr, const char *rules, int group) {
  napi_value result;
  NAPI_CALL(env, napi_create_object(env, &result));

  NAPI_CALL(env, napi_set_named_property_string_utf8(env, result, "model", vdr.model ? vdr.model : ""));
  NAPI_CALL(env, napi_set_named_property_int32(env, result, "group", group));
  NAPI_CALL(env, napi_set_named_property_string_utf8(env, result, "layout", vdr.layout ? vdr.layout : ""));
  NAPI_CALL(env, napi_set_named_property_string_utf8(env, result, "variant", vdr.variant ? vdr.variant : ""));
  NAPI_CALL(env, napi_set_named_property_string_utf8(env, result, "options", vdr.options ? vdr.options : ""));
  NAPI_CALL(env, napi_set_named_property_string_utf8(env, result, "rules", rules ? rules : ""));
  return result;
}

// Frees what XkbRF_GetNamesProp allocated.
static void FreeNamesProp(char *rules, XkbRF_VarDefsRec *vdr) {
  free(rules);
  free(vdr->model);
  free(vdr->layout);
  free(vdr->variant);
  free(vdr->options);
}

// The number of groups (layouts) in the keymap of the X server. Its rules
// names can list fewer: XWayland never updates them.
static int CountXGroups(Display *display) {
  XkbDescPtr desc = XkbAllocKeyboard();
  if (!desc) {
    return 0;
  }
  desc->device_spec = XkbUseCoreKbd;
  int count = 0;
  if (XkbGetControls(display, XkbAllControlsMask, desc) == Success && desc->ctrls) {
    count = desc->ctrls->num_groups;
  }
  XkbFreeKeyboard(desc, 0, True);
  return count;
}

// Every layout of the keymap of the X server, as getKeyboardLayouts() returns them.
static napi_value CreateXKeyboardLayouts(napi_env env, Display *display, const XkbRF_VarDefsRec &vdr, const char *rules) {
  napi_value result;
  NAPI_CALL(env, napi_create_array(env, &result));

  KeyModifierMaskToXModifierMask *mask_provider = &KeyModifierMaskToXModifierMask::GetInstance();
  mask_provider->Initialize(display);
  int count = CountXGroups(display);
  for (int group = 0; group < count; group++) {
    mask_provider->SetGroup(group);
    napi_value info = CreateXKeyboardLayoutInfo(env, vdr, rules, group);
    napi_value mapping = CreateXKeyMap(env, display, mask_provider);
    if (!info || !mapping) {
      return NULL;
    }
    napi_value entry;
    NAPI_CALL(env, napi_create_object(env, &entry));
    NAPI_CALL(env, napi_set_named_property(env, entry, "info", info));
    NAPI_CALL(env, napi_set_named_property(env, entry, "mapping", mapping));
    NAPI_CALL(env, napi_set_element(env, result, group, entry));
  }
  return result;
}

napi_value GetKeyMapImpl(napi_env env, napi_callback_info info) {
  RequestedBackend backend;
  if (!GetRequestedBackend(env, info, &backend)) {
    return NULL;
  }

  napi_value result;

#ifdef NATIVE_KEYMAP_WAYLAND
  if (backend != RequestedBackend::X11) {
    bool handled = false;
    napi_value wayland_result = GetKeyMapWayland(env, usb_keycode_map, sizeof(usb_keycode_map) / sizeof(usb_keycode_map[0]), backend == RequestedBackend::Wayland, &handled);
    if (handled) {
      return wayland_result;
    }
  }
#else
  if (backend == RequestedBackend::Wayland || (backend == RequestedBackend::Default && IsWaylandBackendForced())) {
    // Built without the Wayland backend, which the caller or
    // NATIVE_KEYMAP_BACKEND asked for.
    NAPI_CALL(env, napi_create_object(env, &result));
    return result;
  }
#endif

  Display *display;
  if (!(display = XOpenDisplay(""))) {
    NAPI_CALL(env, napi_create_object(env, &result));
    return result;
  }

  KeyModifierMaskToXModifierMask *mask_provider = &KeyModifierMaskToXModifierMask::GetInstance();
  mask_provider->Initialize(display);
  result = CreateXKeyMap(env, display, mask_provider);

  XFlush(display);
  XCloseDisplay(display);

  return result;
}

napi_value GetCurrentKeyboardLayoutImpl(napi_env env, napi_callback_info info) {
  RequestedBackend backend;
  if (!GetRequestedBackend(env, info, &backend)) {
    return NULL;
  }

  napi_value result;

#ifdef NATIVE_KEYMAP_WAYLAND
  if (backend != RequestedBackend::X11) {
    bool handled = false;
    napi_value wayland_result = GetCurrentKeyboardLayoutWayland(env, backend == RequestedBackend::Wayland, &handled);
    if (handled) {
      return wayland_result;
    }
  }
#else
  if (backend == RequestedBackend::Wayland || (backend == RequestedBackend::Default && IsWaylandBackendForced())) {
    // Built without the Wayland backend, which the caller or
    // NATIVE_KEYMAP_BACKEND asked for.
    NAPI_CALL(env, napi_get_null(env, &result));
    return result;
  }
#endif

  NAPI_CALL(env, napi_get_null(env, &result));

  Display *display;
  if (!(display = XOpenDisplay(""))) {
    return result;
  }

  // See https://www.x.org/releases/X11R7.6/doc/libX11/specs/XKB/xkblib.html#determining_keyboard_state
  XkbStateRec xkb_state;
  XkbGetState(display, XkbUseCoreKbd, &xkb_state);
  int effective_group_index = xkb_state.group;

  XkbRF_VarDefsRec vdr;
  char *tmp = NULL;
  int res = XkbRF_GetNamesProp(display, &tmp, &vdr);
  if (res) {
    result = CreateXKeyboardLayoutInfo(env, vdr, tmp, effective_group_index);
    FreeNamesProp(tmp, &vdr);
  }

  XFlush(display);
  XCloseDisplay(display);
  return result;
}

napi_value GetKeyboardLayoutsImpl(napi_env env, napi_callback_info info) {
  RequestedBackend backend;
  if (!GetRequestedBackend(env, info, &backend)) {
    return NULL;
  }

  napi_value result;

#ifdef NATIVE_KEYMAP_WAYLAND
  if (backend != RequestedBackend::X11) {
    bool handled = false;
    napi_value wayland_result = GetKeyboardLayoutsWayland(env, usb_keycode_map, sizeof(usb_keycode_map) / sizeof(usb_keycode_map[0]), backend == RequestedBackend::Wayland, &handled);
    if (handled) {
      return wayland_result;
    }
  }
#else
  if (backend == RequestedBackend::Wayland || (backend == RequestedBackend::Default && IsWaylandBackendForced())) {
    // Built without the Wayland backend, which the caller or
    // NATIVE_KEYMAP_BACKEND asked for.
    NAPI_CALL(env, napi_create_array(env, &result));
    return result;
  }
#endif

  NAPI_CALL(env, napi_create_array(env, &result));

  Display *display;
  if (!(display = XOpenDisplay(""))) {
    return result;
  }

  XkbRF_VarDefsRec vdr;
  char *rules = NULL;
  if (XkbRF_GetNamesProp(display, &rules, &vdr)) {
    result = CreateXKeyboardLayouts(env, display, vdr, rules);
    FreeNamesProp(rules, &vdr);
  }

  XFlush(display);
  XCloseDisplay(display);
  return result;
}

// The X server can go away while we listen: XWayland can be restarted, a
// nested X server can stop. Xlib then calls the IO error handler and, since
// libX11 1.7, the display's IO error exit handler, which by default exits the
// process. XSetIOErrorExitHandler is resolved at runtime, so that the module
// still loads with an older libX11.
typedef void (*IOErrorExitHandlerFunction)(Display*, void*);
typedef void (*SetIOErrorExitHandlerFunction)(Display*, IOErrorExitHandlerFunction, void*);

struct XListener {
  Display *display = nullptr;
  std::atomic<bool> lost{false};
};

static std::mutex g_x_listeners_mutex;
static std::vector<XListener*> g_x_listeners;
static SetIOErrorExitHandlerFunction g_set_io_error_exit_handler = NULL;
static XIOErrorHandler g_previous_io_error_handler = NULL;
static pthread_once_t g_install_io_error_handlers = PTHREAD_ONCE_INIT;

static int OnXIOError(Display *display) {
  {
    std::lock_guard<std::mutex> lock(g_x_listeners_mutex);
    for (XListener *listener : g_x_listeners) {
      if (listener->display == display) {
        listener->lost = true;
        return 0;
      }
    }
  }
  // Not a listener's display: handle it as before.
  return g_previous_io_error_handler ? g_previous_io_error_handler(display) : 0;
}

static void OnXIOErrorExit(Display*, void*) {
  // Don't exit: the listener connects again.
}

static void InstallXIOErrorHandlers() {
#ifdef RTLD_NOLOAD
  void *libx11 = dlopen("libX11.so.6", RTLD_LAZY | RTLD_NOLOAD);
  if (libx11) {
    void *address = dlsym(libx11, "XSetIOErrorExitHandler");
    memcpy(&g_set_io_error_exit_handler, &address, sizeof(address));
    dlclose(libx11);
  }
#endif
  if (g_set_io_error_exit_handler) {
    // Process-wide: the displays of other code go to the handler installed before.
    // libX11 calls this handler before the display's exit handler, and the
    // default one exits the process, so the exit handler alone can't keep the
    // process alive. If other code replaces this handler later, losing the X
    // server exits the process, as it did before.
    g_previous_io_error_handler = XSetIOErrorHandler(OnXIOError);
  }
}

static bool OpenListenerDisplay(XListener *listener) {
  Display *display = XOpenDisplay("");
  if (!display) {
    return false;
  }
  if (g_set_io_error_exit_handler) {
    g_set_io_error_exit_handler(display, OnXIOErrorExit, NULL);
  }
  std::lock_guard<std::mutex> lock(g_x_listeners_mutex);
  listener->display = display;
  listener->lost = false;
  return true;
}

static void CloseListenerDisplay(XListener *listener) {
  Display *display = listener->display;
  if (!display) {
    return;
  }
  if (!listener->lost) {
    XFlush(display);
  }
  if (!listener->lost || g_set_io_error_exit_handler) {
    XCloseDisplay(display);
  }
  // Else the X server is gone and libX11 is older than 1.7, where closing the
  // display would exit the process: leak it.
  std::lock_guard<std::mutex> lock(g_x_listeners_mutex);
  listener->display = nullptr;
}

static void CleanupXListener(void *arg) {
  XListener *listener = static_cast<XListener*>(arg);
  CloseListenerDisplay(listener);
  {
    std::lock_guard<std::mutex> lock(g_x_listeners_mutex);
    g_x_listeners.erase(std::remove(g_x_listeners.begin(), g_x_listeners.end(), listener), g_x_listeners.end());
  }
  delete listener;
}

// Compare the core keymap's translation data, not Xlib pointers or the event serial.
static std::vector<unsigned long> ReadCoreKeymap(Display *display, unsigned int *device) {
  std::vector<unsigned long> values;
  XkbDescPtr kb = XkbGetMap(display, XkbAllClientInfoMask | XkbVirtualModsMask, XkbUseCoreKbd);
  if (!kb) {
    return values;
  }
  *device = kb->device_spec;
  values.insert(values.end(), {kb->min_key_code, kb->max_key_code, kb->map->num_types});
  for (int i = 0; i < kb->map->num_types; ++i) {
    const XkbKeyTypeRec &type = kb->map->types[i];
    values.insert(values.end(), {type.mods.mask, type.num_levels, type.map_count});
    for (int j = 0; j < type.map_count; ++j) {
      const XkbKTMapEntryRec &entry = type.map[j];
      values.insert(values.end(), {static_cast<unsigned long>(entry.active), entry.mods.mask, entry.level,
                                   type.preserve ? static_cast<unsigned long>(type.preserve[j].mask) : 0UL});
    }
  }
  for (int code = kb->min_key_code; code <= kb->max_key_code; ++code) {
    values.insert(values.end(), {kb->map->modmap[code], XkbKeyGroupInfo(kb, code), XkbKeyGroupsWidth(kb, code)});
    for (int group = 0; group < XkbKeyNumGroups(kb, code); ++group) {
      values.push_back(XkbKeyKeyTypeIndex(kb, code, group));
    }
    KeySym *symbols = XkbKeySymsPtr(kb, code);
    values.insert(values.end(), symbols, symbols + XkbKeyNumSyms(kb, code));
  }
  XkbFreeKeyboard(kb, XkbAllComponentsMask, True);
  return values;
}

static std::string ReadRulesNames(Display *display, Atom property) {
  Atom type;
  int format;
  unsigned long count, remaining;
  unsigned char *bytes = NULL;
  std::string names;
  if (XGetWindowProperty(display, DefaultRootWindow(display), property, 0, _XKB_RF_NAMES_PROP_MAXLEN,
                         False, XA_STRING, &type, &format, &count, &remaining, &bytes) == Success &&
      type == XA_STRING && format == 8 && bytes) {
    names.assign(reinterpret_cast<const char*>(bytes), count);
  }
  XFree(bytes);
  return names;
}

// Notifies changes of the keyboard state until the X server goes away.
static void ListenUntilLost(XListener *listener, int xkb_base_event_code, Atom rules_property, NotificationCallbackData *data) {
  Display *display = listener->display;
  unsigned int device = XkbUseCoreKbd;
  auto keymap = ReadCoreKeymap(display, &device);
  auto rules = ReadRulesNames(display, rules_property);
  XkbStateRec state = {};
  XkbGetState(display, XkbUseCoreKbd, &state);
  // A client may have read the previous layout before this subscription became ready.
  if (!listener->lost) {
    InvokeNotificationCallback(data);
  }
  short lost_events = POLLHUP | POLLERR | POLLNVAL;
  struct pollfd pfd;
  pfd.fd = ConnectionNumber(display);
  pfd.events = POLLIN;
#ifdef POLLRDHUP
  pfd.events |= POLLRDHUP;
  lost_events |= POLLRDHUP;
#endif

  XkbEvent event;
  while (!listener->lost) {
    // Wait for an event or a second, cancellable only here.
    pfd.revents = 0;
    // Synchronous map/property reads can already have moved the next event into Xlib's queue.
    int timeout = XEventsQueued(display, QueuedAlready) ? 0 : 1000;
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
    int ready = poll(&pfd, 1, timeout);
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    if (ready > 0 && (pfd.revents & lost_events)) {
      // Gone: stop before Xlib reads the connection, which exits the process
      // with libX11 older than 1.7.
      listener->lost = true;
      return;
    }

    // XNextEvent waits when no event is queued, and has none to return once
    // the connection is lost: only call it for queued events.
    bool check_map = false, check_group = false, check_rules = false;
    while (!listener->lost && XPending(display)) {
      XNextEvent(display, &event.core);
      if (event.type == PropertyNotify && event.core.xproperty.atom == rules_property) {
        check_rules = true;
      } else if (event.type == xkb_base_event_code) {
        if (event.any.device != device && device != XkbUseCoreKbd &&
            !(event.any.xkb_type == XkbNewKeyboardNotify && (event.new_kbd.changed & XkbNKN_DeviceIDMask) &&
              static_cast<unsigned int>(event.new_kbd.old_device) == device)) {
          continue;
        }
        if (event.any.xkb_type == XkbNewKeyboardNotify || event.any.xkb_type == XkbMapNotify) {
          check_map = true;
        } else if (event.any.xkb_type == XkbStateNotify && (event.state.changed & XkbGroupStateMask)) {
          check_group = true;
        }
      }
    }
    bool changed = false;
    if (check_map && !listener->lost) {
      auto next = ReadCoreKeymap(display, &device);
      changed = next.empty() || next != keymap;
      keymap.swap(next);
    }
    if ((check_group || check_map) && !listener->lost) {
      unsigned char old_group = state.group;
      if (XkbGetState(display, XkbUseCoreKbd, &state) == Success && state.group != old_group) {
        changed = true;
      }
    }
    if (check_rules && !listener->lost) {
      auto next = ReadRulesNames(display, rules_property);
      changed |= next != rules;
      rules.swap(next);
    }
    if (changed && !listener->lost) {
      InvokeNotificationCallback(data);
    }
  }
}

void* ListenToXEvents(void *arg) {
  NotificationCallbackData *data = static_cast<NotificationCallbackData*>(arg);

  // Only cancelled while waiting, never inside Xlib.
  int old_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_state);

  const char *display_name = getenv("DISPLAY");
  int xkblib_major = XkbMajorVersion;
  int xkblib_minor = XkbMinorVersion;
  if (!display_name || !display_name[0] || !XkbLibraryVersion(&xkblib_major, &xkblib_minor)) {
    pthread_setcancelstate(old_state, NULL);
    return NULL;
  }

  pthread_once(&g_install_io_error_handlers, InstallXIOErrorHandlers);

  XListener *listener = new XListener();
  {
    std::lock_guard<std::mutex> lock(g_x_listeners_mutex);
    g_x_listeners.push_back(listener);
  }
  pthread_cleanup_push(CleanupXListener, listener);

  bool has_xkb = true;
  while (has_xkb) {
    if (OpenListenerDisplay(listener)) {
      Display *display = listener->display;
      int opcode = 0;
      int xkb_base_event_code = 0;
      int xkb_base_error_code = 0;
      int major = xkblib_major;
      int minor = xkblib_minor;
      if (XkbQueryExtension(display, &opcode, &xkb_base_event_code, &xkb_base_error_code, &major, &minor)) {
        // A keymap can be replaced without changing the active layout group.
        XkbSelectEvents(display, XkbUseCoreKbd, XkbAllEventsMask, XkbMapNotifyMask | XkbNewKeyboardNotifyMask | XkbStateNotifyMask);
        XkbSelectEventDetails(display, XkbUseCoreKbd, XkbStateNotify, XkbAllStateComponentsMask, XkbGroupStateMask);
        Atom rules_property = XInternAtom(display, _XKB_RF_NAMES_PROP_ATOM, False);
        XSelectInput(display, DefaultRootWindow(display), PropertyChangeMask);
        XFlush(display);
        ListenUntilLost(listener, xkb_base_event_code, rules_property, data);
        CloseListenerDisplay(listener);
        // The X server is gone: callers read the keymap again.
        InvokeNotificationCallback(data);
      } else {
        // An X server without XKB: stop, unless it went away meanwhile.
        has_xkb = listener->lost;
        CloseListenerDisplay(listener);
      }
    }
    if (has_xkb) {
      pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
      poll(NULL, 0, 1000);
      pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    }
  }

  pthread_cleanup_pop(1);
  pthread_setcancelstate(old_state, NULL);
  return NULL;
}

#ifdef NATIVE_KEYMAP_WAYLAND
static void* ListenToWaylandThread(void *arg) {
  ListenToWaylandEvents(static_cast<NotificationCallbackData*>(arg));
  return NULL;
}
#endif

static void* ListenToX11Thread(void *arg) {
  // Choosing the backend can connect to the compositor: don't cancel it midway.
  int old_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_state);
#ifdef NATIVE_KEYMAP_WAYLAND
  bool listen = ShouldListenToX11();
#else
  bool listen = !IsWaylandBackendForced();
#endif
  pthread_setcancelstate(old_state, NULL);
  if (!listen) {
    return NULL;
  }
  return ListenToXEvents(arg);
}

void RegisterKeyboardLayoutChangeListenerImpl(NotificationCallbackData *data) {
#ifdef NATIVE_KEYMAP_WAYLAND
  // In automatic mode both run: the getters read keymaps with several layouts,
  // and the keymap while the compositor is gone, from the X server.
  pthread_create(&data->wayland_tid, NULL, &ListenToWaylandThread, data);
#endif
  pthread_create(&data->tid, NULL, &ListenToX11Thread, data);
}

void DisposeKeyboardLayoutChangeListenerImpl(NotificationCallbackData *data) {
  pthread_cancel(data->tid);
  void *res;
  pthread_join(data->tid, &res);
#ifdef NATIVE_KEYMAP_WAYLAND
  pthread_cancel(data->wayland_tid);
  pthread_join(data->wayland_tid, &res);
#endif
}

napi_value IsISOKeyboardImpl(napi_env env, napi_callback_info info) {
  return napi_fetch_undefined(env);
}

napi_value GetKeyboardBackendsImpl(napi_env env, napi_callback_info info) {
  bool wayland = false;
  bool wayland_is_default = false;
#ifdef NATIVE_KEYMAP_WAYLAND
  GetWaylandStatus(&wayland, &wayland_is_default);
#else
  wayland_is_default = IsWaylandBackendForced();
#endif

  napi_value result;
  NAPI_CALL(env, napi_create_object(env, &result));
  NAPI_CALL(env, napi_set_named_property(env, result, "x11", napi_fetch_boolean(env, IsXServerAvailable())));
  NAPI_CALL(env, napi_set_named_property(env, result, "wayland", napi_fetch_boolean(env, wayland)));
  NAPI_CALL(env, napi_set_named_property_string_utf8(env, result, "default", wayland_is_default ? "wayland" : "x11"));
  return result;
}

} // namespace vscode_keyboard
