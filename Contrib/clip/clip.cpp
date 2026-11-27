// Clip Library
// Copyright (c) 2015-2024 David Capello
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.
//
// This file has been modified (in addition to the copyright above).
// Search for TACENT_CLIP_WAYLAND_SUPPORT to find the modifications.
// The modifications are covered by the ISC licence, which may be
// found at Assets/Licence_Tacent_ISC.txt.

#include "clip.h"
#include "clip_lock_impl.h"

#include <vector>
#include <stdexcept>

#if defined(TACENT_CLIP_WAYLAND_SUPPORT)
  #include "clip_backend_api.h"
#endif

namespace clip {

namespace {

void default_error_handler(ErrorCode code) {
  static const char* err[] = {
    "Cannot lock clipboard",
    "Image format is not supported"
  };
  throw std::runtime_error(err[static_cast<int>(code)]);
}

} // anonymous namespace

error_handler g_error_handler = default_error_handler;

lock::lock(void* native_window_handle)
  : p(new impl(native_window_handle)) {
}

lock::~lock() = default;

bool lock::locked() const {
  return p->locked();
}

bool lock::clear() {
  return p->clear();
}

bool lock::is_convertible(format f) const {
  return p->is_convertible(f);
}

bool lock::set_data(format f, const char* buf, size_t length) {
  return p->set_data(f, buf, length);
}

bool lock::get_data(format f, char* buf, size_t len) const {
  return p->get_data(f, buf, len);
}

size_t lock::get_data_length(format f) const {
  return p->get_data_length(f);
}

#if CLIP_ENABLE_IMAGE

bool lock::set_image(const image& img) {
  return p->set_image(img);
}

bool lock::get_image(image& img) const {
  return p->get_image(img);
}

bool lock::get_image_spec(image_spec& spec) const {
  return p->get_image_spec(spec);
}

#endif // CLIP_ENABLE_IMAGE

#if CLIP_ENABLE_LIST_FORMATS

std::vector<format_info> lock::list_formats() const {
  return p->list_formats();
}

#endif // CLIP_ENABLE_LIST_FORMATS

format empty_format() { return 0; }
format text_format()  { return 1; }
#if CLIP_ENABLE_IMAGE
format image_format() { return 2; }
#endif

bool has(format f) {
  lock l;
  if (l.locked())
    return l.is_convertible(f);
  else
    return false;
}

bool clear() {
  lock l;
  if (l.locked())
    return l.clear();
  else
    return false;
}

bool set_text(const std::string& value) {
  lock l;
  if (l.locked()) {
    l.clear();
    return l.set_data(text_format(), value.c_str(), value.size());
  }
  else
    return false;
}

bool get_text(std::string& value) {
  lock l;
  if (!l.locked())
    return false;

  format f = text_format();
  if (!l.is_convertible(f))
    return false;

  size_t len = l.get_data_length(f);
  if (len > 0) {
    std::vector<char> buf(len);
    l.get_data(f, &buf[0], len);
    value = &buf[0];
    return true;
  }
  else {
    value.clear();
    return true;
  }
}

#if CLIP_ENABLE_IMAGE

bool set_image(const image& img) {
  lock l;
  if (l.locked()) {
    l.clear();
    return l.set_image(img);
  }
  else
    return false;
}

bool get_image(image& img) {
  lock l;
  if (!l.locked())
    return false;

  format f = image_format();
  if (!l.is_convertible(f))
    return false;

  return l.get_image(img);
}

bool get_image_spec(image_spec& spec) {
  lock l;
  if (!l.locked())
    return false;

  format f = image_format();
  if (!l.is_convertible(f))
    return false;

  return l.get_image_spec(spec);
}

#endif // CLIP_ENABLE_IMAGE

void set_error_handler(error_handler handler) {
  g_error_handler = handler;
}

error_handler get_error_handler() {
  return g_error_handler;
}

#if defined(TACENT_CLIP_WAYLAND_SUPPORT)

// ---------------------------------------------------------------------
// Runtime clipboard backend selection.
//
// With TACENT_CLIP_WAYLAND_SUPPORT both the X11 and the Wayland backends are
// compiled into the process (so a single binary works on X11 and on
// Wayland). Each backend provides a clip::backends::api function
// table, and the first one whose claim() succeeds for the current
// session handles all clipboard operations:
//
//   * Wayland backend: claims the session when WAYLAND_DISPLAY is
//     set and a compositor connection can be established.
//   * X11 backend:     claims the session when DISPLAY is set.
//
// clip::lock::impl (normally defined by the platform backend file)
// is defined here and simply delegates to the selected backend.

namespace backends {
  extern const api x11;
  extern const api wayland;
} // namespace backends

namespace {

const backends::api* active_backend() {
  static const backends::api* active = nullptr;
  if (!active) {
    if (backends::wayland.claim())
      active = &backends::wayland;
    else if (backends::x11.claim())
      active = &backends::x11;
  }
  return active;
}

} // anonymous namespace

lock::impl::impl(void* native_handle) : m_locked(false) {
  const backends::api* b = active_backend();
  if (b)
    m_locked = b->try_lock();
}

lock::impl::~impl() {
  const backends::api* b = active_backend();
  if (m_locked && b)
    b->unlock();
}

bool lock::impl::clear() {
  const backends::api* b = active_backend();
  return (b != nullptr) && b->clear();
}

bool lock::impl::is_convertible(format f) const {
  const backends::api* b = active_backend();
  return (b != nullptr) && b->is_convertible(f);
}

bool lock::impl::set_data(format f, const char* buf, size_t len) {
  const backends::api* b = active_backend();
  return (b != nullptr) && b->set_data(f, buf, len);
}

bool lock::impl::get_data(format f, char* buf, size_t len) const {
  const backends::api* b = active_backend();
  return (b != nullptr) && b->get_data(f, buf, len);
}

size_t lock::impl::get_data_length(format f) const {
  const backends::api* b = active_backend();
  return (b != nullptr) ? b->get_data_length(f) : 0;
}

#if CLIP_ENABLE_IMAGE

bool lock::impl::set_image(const image& image) {
  const backends::api* b = active_backend();
  return (b != nullptr) && b->set_image(image);
}

bool lock::impl::get_image(image& output_img) const {
  const backends::api* b = active_backend();
  return (b != nullptr) && b->get_image(output_img);
}

bool lock::impl::get_image_spec(image_spec& spec) const {
  const backends::api* b = active_backend();
  return (b != nullptr) && b->get_image_spec(spec);
}

#endif // CLIP_ENABLE_IMAGE

format register_format(const std::string& name) {
  // The compiled-in clipboard backends (Wayland/X11) do not expose
  // user-defined formats; return an id in the unused range so that
  // callers can still store and compare it.
  static format next_id = 100;
  format id = next_id;
  ++next_id;
  return id;
}

#endif // TACENT_CLIP_WAYLAND_SUPPORT

#ifdef HAVE_XCB_XLIB_H
static int g_x11_timeout = 1000;
void set_x11_wait_timeout(int msecs) { g_x11_timeout = msecs; }
int get_x11_wait_timeout() { return g_x11_timeout; }
#else
void set_x11_wait_timeout(int) { }
int get_x11_wait_timeout() { return 1000; }
#endif

} // namespace clip
