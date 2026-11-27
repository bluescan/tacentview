// This file is an addition to the Clip Library to support the Wayland
// clipboard (text/plain + image/png). It is covered by the ISC licence,
// which may be found at Assets/Licence_Tacent_ISC.txt.
//
// Wayland is connection scoped: every wl_display API call must
// come from a single thread. This backend runs a private
// "dispatch thread" which services a command queue posted by the
// GUI thread and loops
//   process_commands() / wl_display_flush() /
//   wl_display_dispatch_timeout()
// until a new event arrives or ~100 ms elapse.
//
// IMPORTANT: the low-level prepare_read()/poll()/read_events()
// dance must NOT be used manually with this build of libwayland --
// its wl_display_read_events() blocks on an internal condvar and
// deadlocks. The high-level wl_display_dispatch_timeout() API is
// the supported entry point. NOTE: this build treats the timeout
// timespec as a RELATIVE duration (it computes the deadline as
// now + timeout); passing an absolute clock value makes the
// internal poll block for days.
//
// Paste transfers use a socketpair created by the GUI thread: its
// write end is handed to the compositor via wl_data_offer.receive(),
// and the data is read back from the read end. Outgoing transfers
// are served in the wl_data_source "send" event (write all data
// into the provided fd, close it).
//
// The dispatch thread does NOT hold m_mutex while dispatching
// events (doing so deadlocks: listeners re-acquire it), so each
// listener that touches shared state takes m_mutex itself.

#include "clip.h"

#if defined(TACENT_CLIP_WAYLAND_SUPPORT)

#include "clip_backend_api.h"

#include <wayland-client.h>
#include "wayland-scanner/ext-data-control-v1-client-protocol.h"

#include <algorithm>
#include <cassert>
#include <cstdarg>
#include <cerrno>
#include <cstdio>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <poll.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#if CLIP_ENABLE_IMAGE
  #include "clip_png.h"
#endif

namespace clip {
namespace wayland {

namespace {

// How long (in milliseconds) to wait for a clipboard data transfer
// to complete. Mirrors the X11 backend's selection-owner timeout
// (clip::get_x11_wait_timeout(), default 1000 ms).
const int kWaitTimeoutMs = 1000;

enum class CommandType {
  SetSelection,
  Paste,
  ClearSelection,
};

// Completion state for a Paste command, waited on by the GUI thread.
struct PasteState {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  bool success = false;
};

struct Command {
  CommandType type = CommandType::ClearSelection;
  std::string mime;
  std::vector<uint8_t> data;
  struct wl_data_offer* offer = nullptr;
  bool ext_offer = false;   // true when offer is an ext_data_control_offer_v1*
  int read_fd = -1;    // socketpair: read end (owned by the GUI thread)
  int write_fd = -1;   // socketpair: write end (handed to the compositor)
  PasteState* paste = nullptr;
};

class Manager {
public:
  Manager();
  ~Manager();

  // True when the display connection is usable and the data device
  // is ready (checked under the mutex).
  bool ready();

  // True when the current selection offers 'mime' -- either because
  // we set it ourselves (own selection) or because another client
  // set it and advertised the mime type on its data offer.
  bool has_mime(const char* mime);

  // Returns the selection data if WE are the selection owner (no
  // IPC round-trip needed in that case).
  bool own_data(const char* mime, std::string& out);

  // Get the clipboard content for 'mime': from our own memory when
  // we own the selection, otherwise from the offering client.
  bool fetch(const char* mime, std::string& out);

  // Post a "set the selection" command onto the dispatch thread.
  bool post_set_selection(const char* mime, std::vector<uint8_t> data);

  // Post a "clear the selection" command onto the dispatch thread.
  bool post_clear();

  // Paste the 'mime' content from the current selection owner into
  // 'out' (blocks until the data arrives or the timeout expires).
  bool paste_from(const char* mime, std::string& out);

private:
  // -- helpers ------------------------------------------------------------

  void wake();

  // -- dispatch thread ----------------------------------------------------

  void dispatch_loop();
  void process_commands();
  void ensure_objects();
  void handle_command(Command& cmd);

  // -- wl_registry listener -------------------------------------------

  static void global(void* data, struct wl_registry*, uint32_t name, const char* iface, uint32_t version);
  static void global_remove(void*, struct wl_registry*, uint32_t);

  // -- wl_data_device listener ------------------------------------------

  static void data_offer(void* data, struct wl_data_device*, struct wl_data_offer* offer);
  static void dnd_enter(void* data, struct wl_data_device*, uint32_t, struct wl_surface*, int32_t, int32_t, struct wl_data_offer*);
  static void dnd_leave(void* data, struct wl_data_device*);
  static void dnd_motion(void*, struct wl_data_device*, uint32_t, int32_t, int32_t) { }
  static void dnd_drop(void*, struct wl_data_device*) { }
  static void selection(void* data, struct wl_data_device*, struct wl_data_offer* offer);

  // -- wl_data_offer listener -------------------------------------------

  static void offer_mime(void* data, struct wl_data_offer* offer, const char* mime);
  static void offer_source_actions(void*, struct wl_data_offer*, uint32_t) { }
  static void offer_action(void*, struct wl_data_offer*, uint32_t) { }

  // -- wl_data_source listener ------------------------------------------

  static void source_target(void*, struct wl_data_source*, const char*) { }
  static void source_send(void* data, struct wl_data_source*, const char* mime, int32_t fd);
  static void source_cancelled(void* data, struct wl_data_source* source);
  static void source_dnd_drop_performed(void*, struct wl_data_source*) { }
  static void source_dnd_finished(void*, struct wl_data_source*) { }
  static void source_action(void*, struct wl_data_source*, uint32_t) { }

  // -- ext_data_control_source_v1 listener (KWin) -----------------------

  static void ext_source_send(void* data, struct ext_data_control_source_v1*, const char* mime, int32_t fd);
  static void ext_source_cancelled(void* data, struct ext_data_control_source_v1* source);

  // -- ext_data_control_device_v1 listener (clipboard read path) --------

  static void ext_data_offer(void* data, struct ext_data_control_device_v1*, struct ext_data_control_offer_v1* offer);
  static void ext_selection(void* data, struct ext_data_control_device_v1*, struct ext_data_control_offer_v1* offer);
  static void ext_primary_selection(void*, struct ext_data_control_device_v1*, struct ext_data_control_offer_v1*) { }
  static void ext_finished(void* data, struct ext_data_control_device_v1* device);
  static void ext_offer_mime(void* data, struct ext_data_control_offer_v1* offer, const char* mime);

  // -- state (protected by m_mutex) --------------------------------------

  struct wl_display* m_display = nullptr;
  struct wl_registry* m_registry = nullptr;
  struct wl_data_device_manager* m_data_device_manager = nullptr;
  struct wl_data_device* m_data_device = nullptr;
  struct wl_data_source* m_source = nullptr;
  struct wl_data_offer* m_selection_offer = nullptr;
  struct wl_data_offer* m_dnd_offer = nullptr;

  // ext-data-control-v1 (KWin-specific clipboard path whose
  // set_selection request carries NO serial, so it is never rejected
  // by KWin's serial gate on wl_data_device.set_selection).
  struct ext_data_control_manager_v1* m_ext_manager = nullptr;
  struct ext_data_control_device_v1* m_ext_device = nullptr;
  struct ext_data_control_source_v1* m_ext_source = nullptr;

  // ext-data-control selection state (clipboard READ path). KWin
  // broadcasts every clipboard change to ALL ext devices regardless of
  // which window has the focus, and delivers the current selection as
  // soon as a device is bound. That makes it the reliable read path on
  // KWin for background clients: the plain wl_data_device only
  // receives "selection" events for data devices on the SAME client
  // connection as the focused window, and our clipboard connection
  // is separate from the application's window connection.
  std::map<struct ext_data_control_offer_v1*, std::set<std::string> > m_ext_offer_mimes;
  struct ext_data_control_offer_v1* m_ext_selection_offer = nullptr;
  std::set<std::string> m_ext_selection_mimes;

  uint32_t m_seat_name = 0;
  const struct wl_interface* m_seat_iface = nullptr;
  uint32_t m_seat_version = 0;
  uint32_t m_ddm_name = 0;
  const struct wl_interface* m_ddm_iface = nullptr;
  uint32_t m_ddm_version = 0;
  uint32_t m_ext_name = 0;
  const struct wl_interface* m_ext_iface = nullptr;
  uint32_t m_ext_version = 0;

  std::map<struct wl_data_offer*, std::set<std::string> > m_offer_mimes;
  std::set<std::string> m_selection_mimes;

  // Data sources we have already destroyed client-side (e.g. because a
  // newer SetSelection replaced them). The compositor may still deliver
  // a late "cancelled" event for such a source; the listener must not
  // destroy it a second time (protocol error).
  std::set<struct wl_data_source*> m_retired_sources;
  std::set<struct ext_data_control_source_v1*> m_retired_ext_sources;

  bool m_own_selection = false;
  std::string m_own_mime;
  std::vector<uint8_t> m_own_data;

  // Set once the first wl_data_device "selection" event has been
  // dispatched (this tells us whether the clipboard has content).
  bool m_selection_known = false;

  std::thread m_thread;
  bool m_running = false;
  bool m_failed = false;
  int m_wake[2] = { -1, -1 };

  std::mutex m_mutex;
  std::condition_variable m_init_cv;
  std::vector<Command> m_cmds;
};

#if defined(CLIP_WL_DEBUG)
void dbg(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  std::fprintf(stderr, "[wl] ");
  std::vfprintf(stderr, fmt, ap);
  std::fprintf(stderr, "\n");
  std::fflush(stderr);
  va_end(ap);
}
#else
void dbg(const char* fmt, ...) { (void)fmt; }
#endif

Manager::Manager() {
  if (pipe(m_wake) != 0)
    return;
  m_display = wl_display_connect(nullptr);
  if (!m_display)
    return;
  m_registry = wl_display_get_registry(m_display);
  if (!m_registry)
    return;
  static const struct wl_registry_listener registry_listener = {
    &Manager::global,
    &Manager::global_remove,
  };
  wl_registry_add_listener(m_registry, &registry_listener, this);

  m_running = true;
  m_thread = std::thread(&Manager::dispatch_loop, this);

  // Wait (briefly) for the data device to be created AND for the first
  // "selection" event to be dispatched (which tells us the current
  // clipboard mime types), or for the display connection to fail. This
  // makes is_convertible()/get_data() called right after construction
  // already see the existing clipboard content (if any).
  std::unique_lock<std::mutex> lock(m_mutex);
  m_init_cv.wait_for(lock, std::chrono::milliseconds(kWaitTimeoutMs),
    [this] { return ((m_data_device != nullptr) && m_selection_known) || m_failed; });
  dbg("ctor done: data_device=%p selection_known=%d failed=%d",
      (void*)m_data_device, (int)m_selection_known, (int)m_failed);
}

Manager::~Manager() {
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_running = false;
  }
  wake();
  if (m_thread.joinable())
    m_thread.join();
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_ext_source)
      ext_data_control_source_v1_destroy(m_ext_source);
    if (m_ext_selection_offer) {
      m_ext_offer_mimes.erase(m_ext_selection_offer);
      ext_data_control_offer_v1_destroy(m_ext_selection_offer);
    }
    for (auto& kv : m_ext_offer_mimes)
      ext_data_control_offer_v1_destroy(kv.first);
    if (m_ext_device)
      ext_data_control_device_v1_destroy(m_ext_device);
    if (m_ext_manager)
      ext_data_control_manager_v1_destroy(m_ext_manager);
    if (m_source)
      wl_data_source_destroy(m_source);
    if (m_selection_offer)
      wl_data_offer_destroy(m_selection_offer);
    if (m_dnd_offer)
      wl_data_offer_destroy(m_dnd_offer);
    if (m_data_device)
      wl_data_device_release(m_data_device);
    if (m_data_device_manager)
      wl_data_device_manager_destroy(m_data_device_manager);
    if (m_registry)
      wl_proxy_destroy(reinterpret_cast<struct wl_proxy*>(m_registry));
    if (m_display)
      wl_display_disconnect(m_display);
    m_display = nullptr;
    m_registry = nullptr;
  }
  if (m_wake[0] >= 0) {
    close(m_wake[0]);
    close(m_wake[1]);
  }
}

bool Manager::ready() {
  std::lock_guard<std::mutex> lock(m_mutex);
  return !m_failed && (m_data_device != nullptr);
}

bool Manager::has_mime(const char* mime) {
  std::lock_guard<std::mutex> lock(m_mutex);
  const bool own = (m_own_selection && (m_own_mime == mime));
  const bool wl_sel = (m_selection_offer != nullptr)
    && (m_selection_mimes.count(mime) != 0);
  const bool ext_sel = (m_ext_selection_offer != nullptr)
    && (m_ext_selection_mimes.count(mime) != 0);
  return own || wl_sel || ext_sel;
}

bool Manager::own_data(const char* mime, std::string& out) {
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_own_selection && m_own_mime == mime) {
    out.assign(reinterpret_cast<const char*>(m_own_data.data()),
               m_own_data.size());
    return true;
  }
  return false;
}

bool Manager::fetch(const char* mime, std::string& out) {
  const bool own = own_data(mime, out);
  if (own)
    return true;
  if (!has_mime(mime))
    return false;
  return paste_from(mime, out);
}

bool Manager::post_set_selection(const char* mime, std::vector<uint8_t> data) {
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_failed || !m_display)
    return false;
  Command cmd;
  cmd.type = CommandType::SetSelection;
  cmd.mime = mime;
  cmd.data = std::move(data);
  m_cmds.push_back(std::move(cmd));
  wake();
  return true;
}

bool Manager::post_clear() {
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_failed || !m_display)
    return false;
  Command cmd;
  cmd.type = CommandType::ClearSelection;
  m_cmds.push_back(std::move(cmd));
  wake();
  return true;
}

bool Manager::paste_from(const char* mime, std::string& out) {
  struct wl_data_offer* offer = nullptr;
  bool via_ext = false;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_failed || !m_display)
      return false;
    if (m_own_selection)
      return false;   // our own data: use own_data() instead
    // Prefer the ext-data-control offer when it carries the mime: on
    // KWin it is always the current selection (KWin broadcasts every
    // clipboard change to all ext devices and delivers the current
    // selection when a device is bound), while the wl_data_device
    // offer may be stale or absent for our client connection.
    if (m_ext_selection_offer && (m_ext_selection_mimes.count(mime) != 0)) {
      offer = reinterpret_cast<struct wl_data_offer*>(m_ext_selection_offer);
      via_ext = true;
    }
    else if (m_selection_offer && (m_selection_mimes.count(mime) != 0))
      offer = m_selection_offer;
    else
      return false;
  }

  // The receiving end of the transfer pipe. We create the
  // socketpair, hand the write end to the compositor (which relays
  // it to the sending client), and read from this end.
  int sv[2] = { -1, -1 };
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
    return false;

  PasteState ps;
  {
    Command cmd;
    cmd.type = CommandType::Paste;
    cmd.offer = offer;
    cmd.ext_offer = via_ext;
    cmd.mime = mime;
    cmd.read_fd = sv[0];
    cmd.write_fd = sv[1];
    cmd.paste = &ps;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cmds.push_back(std::move(cmd));
    wake();
  }

  {
    std::unique_lock<std::mutex> pslock(ps.mutex);
    ps.cv.wait_for(pslock, std::chrono::milliseconds(kWaitTimeoutMs),
                   [&ps] { return ps.done; });
  }
  if (!ps.done) {
    dbg("paste_from: TIMED OUT waiting for dispatch (mime=%s)", mime);
    close(sv[0]);
    close(sv[1]);
    return false;
  }
  if (!ps.success) {
    dbg("paste_from: dispatch rejected (mime=%s)", mime);
    close(sv[0]);
    return false;
  }

  // Read until EOF. The sending client (our own dispatch thread or
  // another process) writes the data and then closes its end of the
  // pipe.
  struct pollfd pfd;
  pfd.fd = sv[0];
  pfd.events = POLLIN;
  pfd.revents = 0;
  const auto deadline = std::chrono::steady_clock::now()
                     + std::chrono::milliseconds(kWaitTimeoutMs * 2);
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
      break;
    const int ms = static_cast<int>(
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    const int n = poll(&pfd, 1, ms);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (n == 0)
      break;   // timeout
    char buf[8192];
    const ssize_t r = read(sv[0], buf, sizeof(buf));
    if (r <= 0)
      break;   // EOF or error
    out.append(buf, static_cast<size_t>(r));
  }

  close(sv[0]);
  return true;
}

void Manager::wake() {
  if (m_wake[1] >= 0) {
    const char c = 0;
    const ssize_t r = write(m_wake[1], &c, 1);
    (void)r;
  }
}

// ---------------------------------------------------------------------
// Dispatch thread
// ---------------------------------------------------------------------

void Manager::dispatch_loop() {
  // NOTE on the dispatch mechanism: this build of libwayland manages
  // socket reading internally (its wl_display_read_events blocks on an
  // internal condvar), so the low-level prepare_read/poll/read_events
  // dance must NOT be used manually -- it deadlocks. Instead use the
  // high-level blocking dispatch API with a timeout, which lets us
  // wake up regularly to process posted commands.
  while (true) {
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (!m_running)
        return;
    }

    if (wl_display_get_error(m_display) != 0) {
      dbg("dispatch_loop: display in error state; exiting");
      std::lock_guard<std::mutex> lock(m_mutex);
      m_failed = true;
      m_init_cv.notify_all();
      return;
    }

    process_commands();

    // Write out any pending requests (offer/set_selection/receive/...).
    if (m_display)
      wl_display_flush(m_display);

    // Wait (up to 100 ms) for the next compositor event and dispatch
    // it. Returns 0 on an event, -1 on timeout, -2 on connection error.
    // NOTE: this libwayland build computes the deadline as
    // (now + timeout) -- i.e. the timespec is a RELATIVE duration, not
    // an absolute CLOCK_MONOTONIC deadline. Passing an absolute clock
    // value here would make the internal poll block for days.
    const struct timespec rel_timeout = {0, 100 * 1000 * 1000};
    const int r = wl_display_dispatch_timeout(m_display, &rel_timeout);
    if (r == -2) {
      dbg("dispatch_loop: dispatch_timeout reported error; exiting");
      std::lock_guard<std::mutex> lock(m_mutex);
      m_failed = true;
      m_init_cv.notify_all();
      return;
    }

    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (!m_running)
        return;
      if (m_data_device)
        m_init_cv.notify_all();
    }
  }
}

void Manager::process_commands() {
  std::vector<Command> cmds;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const bool had_device = (m_data_device != nullptr);
    ensure_objects();
    cmds.swap(m_cmds);
    if (!had_device && m_data_device)
      m_init_cv.notify_all();
    dbg("process_commands: n=%zu data_device=%p", cmds.size(), (void*)m_data_device);
  }
  for (auto& cmd : cmds)
    handle_command(cmd);
}

// Bind the seat and the data device manager (advertised through the
// registry), and create the data device. Called on the dispatch
// thread once both globals are known (caller holds m_mutex).
void Manager::ensure_objects() {
  if (!m_data_device_manager && m_ddm_iface && m_registry && m_display) {
    m_data_device_manager =
      reinterpret_cast<struct wl_data_device_manager*>(
        wl_registry_bind(m_registry, m_ddm_name, m_ddm_iface, m_ddm_version));
  }
  if (m_data_device_manager && !m_data_device
      && m_seat_iface && m_registry && m_display) {
    struct wl_seat* seat =
      reinterpret_cast<struct wl_seat*>(
        wl_registry_bind(m_registry, m_seat_name, m_seat_iface, m_seat_version));
    if (seat) {
      m_data_device =
        wl_data_device_manager_get_data_device(m_data_device_manager, seat);
      if (m_data_device) {
        static const struct wl_data_device_listener device_listener = {
          &Manager::data_offer,
          &Manager::dnd_enter,
          &Manager::dnd_leave,
          &Manager::dnd_motion,
          &Manager::dnd_drop,
          &Manager::selection,
        };
        wl_data_device_add_listener(m_data_device, &device_listener, this);
      }
      // Optionally set up the KWin clipboard path (ext-data-control-v1).
      // Its set_selection request has no serial argument, which matters
      // because KWin rejects wl_data_device.set_selection calls whose
      // serial is older than the current selection's serial -- a
      // background clipboard client (like us) never sees real input
      // serials, so the standard path silently fails on KWin once any
      // other application has set the clipboard.
      if (m_ext_iface && m_registry && m_display && !m_ext_manager) {
        m_ext_manager = reinterpret_cast<struct ext_data_control_manager_v1*>(
          wl_registry_bind(m_registry, m_ext_name, m_ext_iface, m_ext_version));
      }
      if (m_ext_manager && !m_ext_device) {
        m_ext_device = ext_data_control_manager_v1_get_data_device(m_ext_manager, seat);
        if (m_ext_device) {
          // Attach the selection listener (clipboard READ path):
          // KWin delivers the current selection as soon as the
          // device is bound and broadcasts every later clipboard
          // change to all ext devices regardless of which window has
          // the focus (see the state comment for why the plain
          // wl_data_device path is not delivered on KWin).
          static const struct ext_data_control_device_v1_listener ext_device_listener = {
            &Manager::ext_data_offer,
            &Manager::ext_selection,
            &Manager::ext_finished,
            &Manager::ext_primary_selection,
          };
          ext_data_control_device_v1_add_listener(m_ext_device, &ext_device_listener, this);
        }
      }
      wl_seat_destroy(seat);   // the binding is not needed any more
    }
  }
}

void Manager::handle_command(Command& cmd) {
  std::lock_guard<std::mutex> lock(m_mutex);
  switch (cmd.type) {
    case CommandType::SetSelection: {
      if (m_ext_device && m_ext_manager) {
        // KWin: use the ext-data-control path (no serial, never
        // rejected by the compositor).
        if (m_ext_source) {
          m_retired_ext_sources.insert(m_ext_source);
          ext_data_control_source_v1_destroy(m_ext_source);
          m_ext_source = nullptr;
        }
        m_ext_source = ext_data_control_manager_v1_create_data_source(m_ext_manager);
        if (m_ext_source) {
          static const struct ext_data_control_source_v1_listener ext_source_listener = {
            &Manager::ext_source_send,
            &Manager::ext_source_cancelled,
          };
          ext_data_control_source_v1_add_listener(m_ext_source, &ext_source_listener, this);
          // offer() must be called before set_selection() (protocol
          // requirement: offering after set_selection is an error).
          ext_data_control_source_v1_offer(m_ext_source, cmd.mime.c_str());
          ext_data_control_device_v1_set_selection(m_ext_device, m_ext_source);
          m_own_selection = true;
          m_own_mime = cmd.mime;
          m_own_data = std::move(cmd.data);
          dbg("set_selection(ext): source=%p mime=%s size=%zu",
              (void*)m_ext_source, m_own_mime.c_str(), m_own_data.size());
        }
      }
      else if (m_data_device && m_data_device_manager) {
        if (m_source) {
          // Retire the previous source. The compositor may still send
          // it a late "cancelled" event; remember it so the listener
          // does not destroy it twice.
          m_retired_sources.insert(m_source);
          wl_data_source_destroy(m_source);
          m_source = nullptr;
        }
        m_source = wl_data_device_manager_create_data_source(m_data_device_manager);
        if (m_source) {
          static const struct wl_data_source_listener source_listener = {
            &Manager::source_target,
            &Manager::source_send,
            &Manager::source_cancelled,
            &Manager::source_dnd_drop_performed,
            &Manager::source_dnd_finished,
            &Manager::source_action,
          };
          wl_data_source_add_listener(m_source, &source_listener, this);
          wl_data_source_offer(m_source, cmd.mime.c_str());
          wl_data_device_set_selection(m_data_device, m_source, 0);
          m_own_selection = true;
          m_own_mime = cmd.mime;
          m_own_data = std::move(cmd.data);
          dbg("set_selection: source=%p mime=%s size=%zu",
              (void*)m_source, m_own_mime.c_str(), m_own_data.size());
        }
      }
      break;
    }
    case CommandType::Paste: {
      bool ok = false;
      if (cmd.offer && (cmd.write_fd >= 0)) {
        if (cmd.ext_offer) {
          // ext-data-control offer (KWin): request the data through
          // the fd we created; the compositor relays it to the
          // sending client. (No accept request in this protocol.)
          if (reinterpret_cast<struct wl_data_offer*>(m_ext_selection_offer) == cmd.offer) {
            ext_data_control_offer_v1_receive(
              reinterpret_cast<struct ext_data_control_offer_v1*>(cmd.offer),
              cmd.mime.c_str(), cmd.write_fd);
            ok = true;
          }
        }
        else if (cmd.offer == m_selection_offer) {
          // Accept the mime (data offer v3+), then request the data
          // through the fd we created (the compositor relays it to
          // the sending client).
          if (wl_data_offer_get_version(cmd.offer) >= 3)
            wl_data_offer_accept(cmd.offer, 0, cmd.mime.c_str());
          if (wl_data_offer_get_version(cmd.offer) >= 2)
            wl_data_offer_receive(cmd.offer, cmd.mime.c_str(), cmd.write_fd);
          ok = (wl_data_offer_get_version(cmd.offer) >= 2);
        }
      }
      if (cmd.paste) {
        std::lock_guard<std::mutex> pslock(cmd.paste->mutex);
        cmd.paste->done = true;
        cmd.paste->success = ok;
        cmd.paste->cv.notify_all();
      }
      dbg("paste: offer=%p sel=%p mime=%s ok=%d", (void*)cmd.offer,
          (void*)m_selection_offer, cmd.mime.c_str(), (int)ok);
      // We are done with our copy of the write end (the compositor
      // relayed it to the sending client). The GUI thread owns the
      // read end and always closes it.
      if (cmd.write_fd >= 0)
        close(cmd.write_fd);
      break;
    }
    case CommandType::ClearSelection: {
      if (m_ext_device)
        ext_data_control_device_v1_set_selection(m_ext_device, nullptr);
      else if (m_data_device)
        wl_data_device_set_selection(m_data_device, nullptr, 0);
      // Our previous data source (if any) will get a "cancelled"
      // event from the compositor.
      m_own_selection = false;
      m_own_mime.clear();
      m_own_data.clear();
      break;
    }
  }
  // Flush the marshalled requests out to the compositor.
  if (m_display)
    wl_display_flush(m_display);
}

// ---------------------------------------------------------------------
// Wayland event listeners
// (all of them run on the dispatch thread inside
// wl_display_dispatch_timeout(); the dispatch loop does NOT hold
// m_mutex while dispatching, so each listener that touches state must
// lock it itself)
// ---------------------------------------------------------------------

void Manager::global(void* data, struct wl_registry*, uint32_t name, const char* iface, uint32_t version) {
  Manager* m = reinterpret_cast<Manager*>(data);
  if (!iface)
    return;
  if (strcmp(iface, "wl_seat") == 0) {
    m->m_seat_name = name;
    m->m_seat_iface = &wl_seat_interface;
    m->m_seat_version = version;
  }
  else if (strcmp(iface, "wl_data_device_manager") == 0) {
    m->m_ddm_name = name;
    m->m_ddm_iface = &wl_data_device_manager_interface;
    m->m_ddm_version = version;
  }
  else if (strcmp(iface, "ext_data_control_manager_v1") == 0) {
    m->m_ext_name = name;
    m->m_ext_iface = &ext_data_control_manager_v1_interface;
    m->m_ext_version = version;
  }
}

void Manager::global_remove(void*, struct wl_registry*, uint32_t) {
  // The seat / data device manager global disappeared while
  // connected; we only need it to create the data device, so
  // there is nothing to do.
}

void Manager::data_offer(void* data, struct wl_data_device*, struct wl_data_offer* offer) {
  Manager* m = reinterpret_cast<Manager*>(data);
  {
    std::lock_guard<std::mutex> lock(m->m_mutex);
    m->m_offer_mimes.emplace(offer, std::set<std::string>());
  }
  static const struct wl_data_offer_listener offer_listener = {
    &Manager::offer_mime,
    &Manager::offer_source_actions,
    &Manager::offer_action,
  };
  wl_data_offer_add_listener(offer, &offer_listener, m);
}

void Manager::dnd_enter(void* data, struct wl_data_device*, uint32_t, struct wl_surface*, int32_t, int32_t, struct wl_data_offer* offer) {
  Manager* m = reinterpret_cast<Manager*>(data);
  std::lock_guard<std::mutex> lock(m->m_mutex);
  m->m_dnd_offer = offer;
}

void Manager::dnd_leave(void* data, struct wl_data_device*) {
  Manager* m = reinterpret_cast<Manager*>(data);
  std::lock_guard<std::mutex> lock(m->m_mutex);
  if (m->m_dnd_offer) {
    m->m_offer_mimes.erase(m->m_dnd_offer);
    wl_data_offer_destroy(m->m_dnd_offer);
    m->m_dnd_offer = nullptr;
  }
}

void Manager::selection(void* data, struct wl_data_device*, struct wl_data_offer* offer) {
  Manager* m = reinterpret_cast<Manager*>(data);
  std::lock_guard<std::mutex> lock(m->m_mutex);
  m->m_selection_known = true;
  if (m->m_selection_offer && (m->m_selection_offer != offer)) {
    m->m_offer_mimes.erase(m->m_selection_offer);
    wl_data_offer_destroy(m->m_selection_offer);
  }
  m->m_selection_offer = offer;
  if (!offer) {
    m->m_selection_mimes.clear();
    return;
  }
  const auto it = m->m_offer_mimes.find(offer);
  if (it != m->m_offer_mimes.end())
    m->m_selection_mimes = it->second;
  else
    m->m_selection_mimes.clear();
  dbg("selection: offer=%p mimes=%zu", (void*)offer, m->m_selection_mimes.size());
}

void Manager::offer_mime(void* data, struct wl_data_offer* offer, const char* mime) {
  Manager* m = reinterpret_cast<Manager*>(data);
  if (!mime)
    return;
  std::lock_guard<std::mutex> lock(m->m_mutex);
  const auto it = m->m_offer_mimes.find(offer);
  if (it != m->m_offer_mimes.end())
    it->second.insert(mime);
}

void Manager::ext_data_offer(void* data, struct ext_data_control_device_v1*, struct ext_data_control_offer_v1* offer) {
  Manager* m = reinterpret_cast<Manager*>(data);
  {
    std::lock_guard<std::mutex> lock(m->m_mutex);
    m->m_ext_offer_mimes.emplace(offer, std::set<std::string>());
  }
  static const struct ext_data_control_offer_v1_listener ext_offer_listener = {
    &Manager::ext_offer_mime,
  };
  ext_data_control_offer_v1_add_listener(offer, &ext_offer_listener, m);
}

void Manager::ext_offer_mime(void* data, struct ext_data_control_offer_v1* offer, const char* mime) {
  Manager* m = reinterpret_cast<Manager*>(data);
  if (!mime)
    return;
  std::lock_guard<std::mutex> lock(m->m_mutex);
  const auto it = m->m_ext_offer_mimes.find(offer);
  if (it != m->m_ext_offer_mimes.end())
    it->second.insert(mime);
}

void Manager::ext_selection(void* data, struct ext_data_control_device_v1*, struct ext_data_control_offer_v1* offer) {
  Manager* m = reinterpret_cast<Manager*>(data);
  std::lock_guard<std::mutex> lock(m->m_mutex);
  m->m_selection_known = true;
  if (m->m_ext_selection_offer && (m->m_ext_selection_offer != offer)) {
    m->m_ext_offer_mimes.erase(m->m_ext_selection_offer);
    ext_data_control_offer_v1_destroy(m->m_ext_selection_offer);
  }
  m->m_ext_selection_offer = offer;
  if (!offer) {
    m->m_ext_selection_mimes.clear();
    dbg("ext_selection: cleared");
    return;
  }
  const auto it = m->m_ext_offer_mimes.find(offer);
  if (it != m->m_ext_offer_mimes.end())
    m->m_ext_selection_mimes = it->second;
  else
    m->m_ext_selection_mimes.clear();
  dbg("ext_selection: offer=%p mimes=%zu", (void*)offer, m->m_ext_selection_mimes.size());
}

void Manager::ext_finished(void* data, struct ext_data_control_device_v1* device) {
  Manager* m = reinterpret_cast<Manager*>(data);
  std::lock_guard<std::mutex> lock(m->m_mutex);
  if (m->m_ext_device != device)
    return;
  if (m->m_ext_selection_offer) {
    m->m_ext_offer_mimes.erase(m->m_ext_selection_offer);
    ext_data_control_offer_v1_destroy(m->m_ext_selection_offer);
  }
  for (auto& kv : m->m_ext_offer_mimes)
    ext_data_control_offer_v1_destroy(kv.first);
  m->m_ext_offer_mimes.clear();
  m->m_ext_selection_offer = nullptr;
  m->m_ext_selection_mimes.clear();
  // The compositor said this device is no longer valid; retire it
  // (the write path will then fall back to wl_data_device).
  ext_data_control_device_v1_destroy(device);
  m->m_ext_device = nullptr;
  dbg("ext_finished: device invalidated");
}

// Write the full payload into 'fd' (a pipe end the compositor
// created for the receiving client) and close it -- the EOF signals
// the end of the data.
static void send_payload(const std::vector<uint8_t>& payload, int fd) {
  // Write everything (without the lock), without deadlocking if the
  // receiver is slow to read: the kernel buffers most clipboard
  // content, anything bigger is drained with a bounded poll.
  if (fd < 0)
    return;
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

  size_t off = 0;
  while (off < payload.size()) {
    const ssize_t w = write(fd, payload.data() + off, payload.size() - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      if ((errno == EAGAIN) || (errno == EWOULDBLOCK)) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        if (poll(&pfd, 1, 1000) <= 0)
          break;
        continue;
      }
      break;
    }
    off += static_cast<size_t>(w);
  }
  close(fd);
}

// The compositor asks us to serve the selection content (standard
// wl_data_source path).
void Manager::source_send(void* data, struct wl_data_source* source, const char* mime, int32_t fd) {
  Manager* m = reinterpret_cast<Manager*>(data);
  std::vector<uint8_t> payload;
  {
    std::lock_guard<std::mutex> lock(m->m_mutex);
    // Only serve data for our CURRENT selection source. A "send" for
    // a source that has already been replaced must be declined --
    // m_own_* now holds the NEW selection's data, which would be
    // wrong content for the old source.
    if (!(m->m_own_selection && (m->m_source == source) && mime && (m->m_own_mime == mime))) {
      if (fd >= 0) {
        dbg("source_send: refusing stale/unknown request mime=%s own=%s",
            mime ? mime : "?", m->m_own_mime.c_str());
        close(fd);
      }
      return;
    }
    payload = m->m_own_data;
  }
  dbg("source_send: serving %s (%zu bytes) fd=%d", mime, payload.size(), (int)fd);
  send_payload(payload, fd);
}

// The compositor asks us to serve the selection content
// (ext-data-control path, KWin).
void Manager::ext_source_send(void* data, struct ext_data_control_source_v1* source, const char* mime, int32_t fd) {
  Manager* m = reinterpret_cast<Manager*>(data);
  std::vector<uint8_t> payload;
  {
    std::lock_guard<std::mutex> lock(m->m_mutex);
    if (!(m->m_own_selection && (m->m_ext_source == source) && mime && (m->m_own_mime == mime))) {
      if (fd >= 0) {
        dbg("ext_source_send: refusing stale/unknown request mime=%s own=%s",
            mime ? mime : "?", m->m_own_mime.c_str());
        close(fd);
      }
      return;
    }
    payload = m->m_own_data;
  }
  dbg("ext_source_send: serving %s (%zu bytes) fd=%d", mime, payload.size(), (int)fd);
  send_payload(payload, fd);
}

// The selection was taken by another client (or cleared): our data
// source is no longer in use.
void Manager::source_cancelled(void* data, struct wl_data_source* source) {
  Manager* m = reinterpret_cast<Manager*>(data);
  std::lock_guard<std::mutex> lock(m->m_mutex);
  if (m->m_source == source) {
    m->m_source = nullptr;
    m->m_own_selection = false;
    m->m_own_mime.clear();
    m->m_own_data.clear();
  }
  // If we already destroyed this source ourselves (a newer SetSelection
  // replaced it), this "cancelled" event is stale: skip the destroy.
  if (m->m_retired_sources.erase(source) == 0)
    wl_data_source_destroy(source);
}

// The selection was taken by another client (or cleared) on the
// ext-data-control path: our data source is no longer in use.
void Manager::ext_source_cancelled(void* data, struct ext_data_control_source_v1* source) {
  Manager* m = reinterpret_cast<Manager*>(data);
  std::lock_guard<std::mutex> lock(m->m_mutex);
  if (m->m_ext_source == source) {
    m->m_ext_source = nullptr;
    m->m_own_selection = false;
    m->m_own_mime.clear();
    m->m_own_data.clear();
  }
  if (m->m_retired_ext_sources.erase(source) == 0)
    ext_data_control_source_v1_destroy(source);
}

// ---------------------------------------------------------------------
// Backend singleton
// ---------------------------------------------------------------------

Manager* manager = nullptr;

void delete_manager_atexit() {
  if (manager) {
    delete manager;
    manager = nullptr;
  }
}

// Lazily connects to the Wayland compositor (only when running in a
// Wayland session, i.e. WAYLAND_DISPLAY is set). Returns the
// manager, or null when it could not be initialized.
Manager* get_manager() {
  static bool attempted = false;
  if (!attempted) {
    attempted = true;
    const char* wayland_display = std::getenv("WAYLAND_DISPLAY");
    if (wayland_display && *wayland_display) {
      Manager* m = new Manager();
      if (m->ready()) {
        manager = m;
        std::atexit(delete_manager_atexit);
      }
      else
        delete m;
    }
  }
  return manager;
}

} // anonymous namespace
} // namespace wayland

// ---------------------------------------------------------------------
// clip::backends::api table (selected by clip.cpp at runtime)
// ---------------------------------------------------------------------

namespace backends {

namespace {

const char* mime_for_format(format f) {
  if (f == text_format())
    return "text/plain";
#if CLIP_ENABLE_IMAGE
  if (f == image_format())
    return "image/png";
#endif
  return nullptr;
}

bool wl_claim() {
  return wayland::get_manager() != nullptr;
}

// The Wayland backend serializes clipboard operations through its
// dispatch thread, so there is no separate lock to acquire.
bool wl_try_lock() {
  return wayland::get_manager() != nullptr;
}

void wl_unlock() {
}

bool wl_clear() {
  wayland::Manager* m = wayland::get_manager();
  return (m != nullptr) && m->post_clear();
}

bool wl_is_convertible(format f) {
  wayland::Manager* m = wayland::get_manager();
  const char* mime = mime_for_format(f);
  return (m != nullptr) && (mime != nullptr) && m->has_mime(mime);
}

bool wl_set_data(format f, const char* buf, size_t len) {
  wayland::Manager* m = wayland::get_manager();
  const char* mime = mime_for_format(f);
  if (!m || !mime)
    return false;
  std::vector<uint8_t> data(len);
  if (buf && len)
    std::copy(buf, buf + len, data.begin());
  if ((f == text_format()) && !data.empty() && (data.back() != 0))
    data.push_back(0);   // keep text NUL-terminated like the X11 backend
  return m->post_set_selection(mime, std::move(data));
}

bool wl_get_data(format f, char* buf, size_t len) {
  assert(buf);
  if (!buf)
    return false;
  wayland::Manager* m = wayland::get_manager();
  const char* mime = mime_for_format(f);
  if (!m || !mime)
    return false;
  std::string value;
  if (!m->fetch(mime, value))
    return false;
  const size_t n = std::min(len, value.size());
  if (n)
    std::copy(value.begin(), value.begin() + n, buf);
  if ((f == text_format()) && (n < len))
    buf[n] = 0;
  return true;
}

size_t wl_get_data_length(format f) {
  wayland::Manager* m = wayland::get_manager();
  const char* mime = mime_for_format(f);
  if (!m || !mime)
    return 0;
  std::string value;
  if (!m->fetch(mime, value))
    return 0;
  size_t len = value.size();
  if ((f == text_format()) && (len > 0))
    ++len;   // room for the NUL terminator
  return len;
}

#if CLIP_ENABLE_IMAGE

#if defined(HAVE_PNG_H)

bool wl_set_image(const image& img) {
  wayland::Manager* m = wayland::get_manager();
  if (!m)
    return false;
  std::vector<uint8_t> png;
  if (!common::write_png(img, png))
    return false;
  return m->post_set_selection("image/png", std::move(png));
}

bool wl_get_image(image& img) {
  wayland::Manager* m = wayland::get_manager();
  if (!m)
    return false;
  std::string png;
  const bool f = m->fetch("image/png", png);
  if (!f)
    return false;
  return common::read_png(reinterpret_cast<const uint8_t*>(png.data()),
                          png.size(), &img, nullptr);
}

bool wl_get_image_spec(image_spec& spec) {
  wayland::Manager* m = wayland::get_manager();
  if (!m)
    return false;
  std::string png;
  if (!m->fetch("image/png", png))
    return false;
  return common::read_png(reinterpret_cast<const uint8_t*>(png.data()),
                          png.size(), nullptr, &spec);
}

#else // !HAVE_PNG_H

// No PNG codec available: image clipboard is not supported.
bool wl_set_image(const image&) { return false; }
bool wl_get_image(image&) { return false; }
bool wl_get_image_spec(image_spec&) { return false; }

#endif // HAVE_PNG_H

#endif // CLIP_ENABLE_IMAGE

} // anonymous namespace

extern const api wayland = {
  &wl_claim,
  &wl_try_lock,
  &wl_unlock,
  &wl_clear,
  &wl_is_convertible,
  &wl_set_data,
  &wl_get_data,
  &wl_get_data_length,
#if CLIP_ENABLE_IMAGE
  &wl_set_image,
  &wl_get_image,
  &wl_get_image_spec,
#endif
};

} // namespace backends
} // namespace clip

#endif // TACENT_CLIP_WAYLAND_SUPPORT





