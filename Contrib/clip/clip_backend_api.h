// This file is an addition to the Clip library to support the Wayland
// clipboard (see clip_wayland.cpp). It is not part of the upstream
// Clip library.
//
// It is covered by the ISC licence, which may be found at
// Assets/Licence_Tacent_ISC.txt.

#ifndef CLIP_BACKEND_API_H_INCLUDED
#define CLIP_BACKEND_API_H_INCLUDED

// Internal clipboard backend dispatch.
//
// This is used when more than one clipboard backend is compiled into
// the same process (e.g. the X11 and the Wayland backends on Linux),
// so that a single binary works on both X11 and Wayland sessions.
//
// Every backend defines a `clip::backends::api` function table:
//
//   * claim()        -- called once, at most, per process. Returns true
//                       if this backend should handle clipboard
//                       operations for the current session (typically:
//                       the relevant session environment variable is
//                       set and the connection can be established).
//   * try_lock()     -- acquire the backend's clipboard-operation lock.
//   * unlock()       -- release it.
//   * ...            -- the remaining functions implement the same
//                       contract as clip::lock::impl.
//
// clip.cpp keeps the lock::impl definitions (guarded by
// TACENT_CLIP_WAYLAND_SUPPORT) which delegate to the first backend whose
// claim() succeeds (Wayland first, then X11).

#include "clip.h"

namespace clip {
namespace backends {

struct api {
  bool (*claim)();
  bool (*try_lock)();
  void (*unlock)();
  bool (*clear)();
  bool (*is_convertible)(format f);
  bool (*set_data)(format f, const char* buf, size_t len);
  bool (*get_data)(format f, char* buf, size_t len);
  size_t (*get_data_length)(format f);
#if CLIP_ENABLE_IMAGE
  bool (*set_image)(const image& img);
  bool (*get_image)(image& img);
  bool (*get_image_spec)(image_spec& spec);
#endif
};

} // namespace backends
} // namespace clip

#endif