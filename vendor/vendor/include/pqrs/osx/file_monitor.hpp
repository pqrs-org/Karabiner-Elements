#pragma once

// pqrs::osx::file_monitor v4.0.0

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::file_monitor` can be used safely in a multi-threaded environment.

// Limitation:
//
// pqrs::osx::file_monitor signals `file_changed` slot just after the file is closed.
// Thus, we cannot use file_monitor to observe /var/log/xxx.log since
// these files are not closed while the owner process is running.

#include <CoreServices/CoreServices.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <pqrs/cf/array.hpp>
#include <pqrs/cf/string.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/filesystem.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/file_monitor/impl/watched_path.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pqrs::osx {
class file_monitor final : public dispatcher::extra::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct parameters final {
    std::vector<std::string> files;

    // Maximum file size in bytes. An unset value imposes no size limit.
    std::optional<size_t> max_file_size;
  };

  enum class availability {
    unavailable,
    available,
  };

  friend std::ostream& operator<<(std::ostream& stream, availability value) {
    switch (value) {
      case availability::unavailable:
        return stream << "unavailable";
      case availability::available:
        return stream << "available";
    }

    std::unreachable();
  }

  // A read-only snapshot. An empty pointer means the file is unavailable.
  using file_body_ptr = std::shared_ptr<const std::vector<uint8_t>>;

  struct handlers final {
    std::function<void(const std::string& watched_file, availability value)> watched_file_availability_changed{};
    std::function<void(const std::string& changed_file_path, file_body_ptr changed_file_body)> file_changed{};
    std::function<void(const std::string& message)> error_occurred{};
  };

  // Omitted handlers are ignored. Handlers run on the dispatcher thread.
  // Lvalues are copied. Rvalues are cleared when their handlers are taken.
  // Keep the connection while notifications are needed and reset or destroy
  // it outside its callbacks.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) {
    return connect(handlers(callbacks));
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    if (!callbacks.watched_file_availability_changed &&
        !callbacks.file_changed &&
        !callbacks.error_occurred) {
      return {};
    }

    handlers stored;
    stored.watched_file_availability_changed.swap(callbacks.watched_file_availability_changed);
    stored.file_changed.swap(callbacks.file_changed);
    stored.error_occurred.swap(callbacks.error_occurred);
    return notifications_.connect([callbacks = std::move(stored)](const notification& event) {
      std::visit(
          [&](const auto& payload) {
            payload.deliver(callbacks);
          },
          event);
    });
  }

  // Methods

  file_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
               const parameters& parameters) : dispatcher_client(weak_dispatcher),
                                               parameters_(parameters) {
    queue_ = dispatch_queue_create("org.pqrs.osx.file_monitor", DISPATCH_QUEUE_SERIAL);
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  ~file_monitor() override {
    // Detach first to finish any running dispatcher work and reject new work
    // from native callbacks while their watchers are being retired.
    detach_from_dispatcher();

    // FSEvents callbacks use this same serial queue and carry `this` as their
    // context. Invalidate the streams here so callbacks already running finish
    // before the streams are unscheduled and the monitor is destroyed.
    dispatch_sync(queue_, ^{
      vnode_watches_.clear();
      for (const auto& [root, stream] : streams_) {
        release_stream(stream, true);
      }
    });

    dispatch_release(queue_);
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      if (!ready()) {
        update_stream();
      }
    });
  }

  // Returns whether monitoring is active. Initial file notifications are
  // delivered asynchronously after it starts.
  [[nodiscard]] bool ready() const noexcept {
    return ready_.load();
  }

  void enqueue_file_changed(const std::string& file_path) {
    enqueue_to_dispatcher([this, file_path] {
      if (auto it = file_bodies_.find(file_path);
          it != std::end(file_bodies_)) {
        emit_file_changed(file_path, it->second);
      }
    });
  }

private:
  struct file_availability_notification {
    const std::string& path;
    availability value;

    void deliver(const handlers& callbacks) const {
      if (callbacks.watched_file_availability_changed) {
        callbacks.watched_file_availability_changed(path, value);
      }
    }
  };

  struct file_change_notification {
    const std::string& path;
    const file_body_ptr& body;

    void deliver(const handlers& callbacks) const {
      if (callbacks.file_changed) {
        callbacks.file_changed(path, body);
      }
    }
  };

  struct error_notification {
    const std::string& message;

    void deliver(const handlers& callbacks) const {
      if (callbacks.error_occurred) {
        callbacks.error_occurred(message);
      }
    }
  };

  // Notifications borrow their values for synchronous delivery on the dispatcher.
  using notification = std::variant<file_availability_notification, file_change_notification, error_notification>;
  signal_slot::signal<void(const notification&)> notifications_;

  using watched_path = file_monitor_impl::watched_path;
  using stream_directories = std::unordered_set<std::string>;
  using vnode_directories = std::unordered_map<std::string, unsigned long>;
  static constexpr unsigned long vnode_invalidation_flags = DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE;

  // Start a replacement before retiring the previous stream for this root.
  bool replace_stream(const std::string& root, FSEventStreamRef& current_stream) {
    auto directories = cf::make_cf_mutable_array();
    auto directory = cf::make_cf_string(root);
    if (!directories || !directory) {
      return false;
    }
    CFArrayAppendValue(*directories, *directory);

    FSEventStreamContext context{0};
    context.info = this;
    auto stream = FSEventStreamCreate(kCFAllocatorDefault,
                                      static_stream_callback,
                                      &context,
                                      *directories,
                                      kFSEventStreamEventIdSinceNow,
                                      0.1, // 100 ms
                                      kFSEventStreamCreateFlagMarkSelf |
                                          kFSEventStreamCreateFlagFileEvents);
    if (!stream) {
      emit_error("FSEventStreamCreate is failed.");
      return false;
    }

    FSEventStreamSetDispatchQueue(stream, queue_);
    if (!FSEventStreamStart(stream)) {
      release_stream(stream, false);
      emit_error("FSEventStreamStart is failed.");
      return false;
    }

    release_stream(std::exchange(current_stream, stream), true);
    return true;
  }

  static void release_stream(FSEventStreamRef stream, bool stop) {
    if (stream) {
      if (stop) {
        FSEventStreamStop(stream);
      }
      FSEventStreamInvalidate(stream);
      FSEventStreamRelease(stream);
    }
  }

  struct fs_event {
    std::filesystem::path path;
    FSEventStreamEventFlags flags;
  };

  enum class file_event_kind {
    none,
    own_directory,
    own_file,
    external_or_coalesced,
  };

  enum class file_refresh {
    contents_and_availability,
    availability_only,
  };

  struct vnode_event {
    std::filesystem::path directory;
    bool invalidated;
    bool attributes_changed;
  };

  stream_directories update_fsevent_streams(const stream_directories& roots,
                                            const std::string& root_to_restart,
                                            const std::optional<vnode_event>& directory_event) {
    stream_directories changed_roots;
    std::erase_if(streams_, [&](const auto& entry) {
      if (roots.contains(entry.first)) {
        return false;
      }
      changed_roots.insert(entry.first);
      release_stream(entry.second, true);
      return true;
    });

    for (const auto& root : roots) {
      const bool invalidated = directory_event && directory_event->invalidated &&
                               file_monitor_impl::contains_path(directory_event->directory, std::filesystem::path(root));
      const auto [entry, inserted] = streams_.try_emplace(root, nullptr);
      if (!inserted && root != root_to_restart && !invalidated) {
        continue;
      }

      if (replace_stream(root, entry->second)) {
        changed_roots.insert(root);
      } else if (inserted) {
        streams_.erase(entry);
      }
    }
    return changed_roots;
  }

  static void static_stream_callback(ConstFSEventStreamRef stream,
                                     void* client_callback_info,
                                     size_t num_events,
                                     void* event_paths,
                                     const FSEventStreamEventFlags event_flags[],
                                     const FSEventStreamEventId event_ids[]) {
    auto self = reinterpret_cast<file_monitor*>(client_callback_info);
    if (!self) {
      return;
    }

    pqrs::not_null_shared_ptr_t<std::vector<fs_event>> fs_events(std::make_shared<std::vector<fs_event>>());

    auto paths = static_cast<const char**>(event_paths);
    for (size_t i = 0; i < num_events; ++i) {
      if (paths[i]) {
        fs_events->push_back({paths[i],
                              event_flags[i]});
      }
    }

    // Keep the originating stream alive until the dispatcher can distinguish
    // its events from events queued by a replacement stream.
    auto source = const_cast<FSEventStreamRef>(stream);
    FSEventStreamRetain(source);
    std::shared_ptr<std::remove_pointer_t<FSEventStreamRef>> retained_stream(source, FSEventStreamRelease);
    self->enqueue_to_dispatcher([self, fs_events, retained_stream] {
      const auto stream = std::ranges::find_if(self->streams_, [&](const auto& entry) {
        return entry.second == retained_stream.get();
      });
      if (stream != self->streams_.end()) {
        self->update_stream(*fs_events, std::nullopt, stream->first);
      }
    });
  }

  // Recheck the current watch state after the current update finishes.
  void enqueue_stream_update_retry() {
    enqueue_to_dispatcher([this] {
      update_stream();
    });
  }

  // This method is executed in the dispatcher thread.
  void update_stream(const std::vector<fs_event>& events = {},
                     const std::optional<vnode_event>& directory_event = std::nullopt,
                     std::string event_root = {}) {
    // A changed root can leave the stream attached to the old directory, and
    // dropped events leave gaps in the file history. Restart the source stream
    // and reread its files in either case.
    const bool force_restart = std::ranges::any_of(events, [](const auto& event) {
      return event.flags & (kFSEventStreamEventFlagRootChanged |
                            kFSEventStreamEventFlagKernelDropped |
                            kFSEventStreamEventFlagUserDropped);
    });

    // Use FSEvents for file changes. Register the resolved target's existing
    // parent so writes and atomic replacements are reported at the same path,
    // even when the file's inode changes.
    //
    // The target's parent and its ancestors also need to be watched. Moving or
    // removing an ancestor can make the original path inaccessible while the
    // target file still exists.
    //
    // FSEvents watches recursively. Registering an ancestor would bring
    // unrelated subtrees into scope and can generate large volumes of file
    // events. Use vnode watches for directory moves, removals, and direct entry
    // changes, keeping FSEvents roots scoped to resolved target parents.
    //
    // A vnode watch follows the open filesystem object. Watching each file this
    // way would require a descriptor per file and reopening it after an atomic
    // replacement. An FSEvents stream can serve multiple files in a directory
    // and report updates even when the underlying file objects change.
    //
    // Keep one stream per target parent. If one root moves, the other streams
    // retain their queued file events and can still classify writes with OwnEvent.
    //
    // FSEvents with kFSEventStreamCreateFlagMarkSelf also provides
    // kFSEventStreamEventFlagOwnEvent. This lets us refresh the cached contents
    // while suppressing file_changed for changes attributed to this process.
    // Vnode notifications identify the kind of change and carry no writer
    // identity, so they cannot provide that distinction.
    //
    // While the target parent is missing, watch direct entry changes in the
    // nearest existing ancestor. Move that watch closer as directories appear
    // and start FSEvents once the target parent exists. When an ancestor moves,
    // reopen the vnode watches below it and restart any affected FSEvents stream
    // even if its root path strings stay the same.
    //
    // Watch direct entry changes in each symlink's parent to detect replacement
    // of the link itself. For "/tmp", a vnode watch on "/" sees these entry
    // changes and avoids a recursive FSEvents watch on "/". For "bridge/../config",
    // also watch "bridge" itself because the original path must still traverse
    // it. When it disappears, watch the nearest existing ancestor for its return.
    //
    // Vnode monitoring requires permission to open the directory with O_EVTONLY.
    // A file can be readable by name even if opening its parent returns EACCES.
    // Report that failure through error_occurred and keep any other watches
    // active. FSEvents stays scoped to resolved target parents.
    // Vnode and FSEvents can report changes to the same path in either order.
    // Resolve the current targets on each update and retain the previous
    // resolution for comparison until this update finishes.
    auto paths = resolve_watched_paths(watched_paths_);
    const auto roots = make_stream_roots(paths);
    // Keep track of streams added, replaced, or removed so their files can
    // be reread even when their resolved paths are unchanged.
    const auto changed_roots = update_fsevent_streams(roots, force_restart ? event_root : std::string{}, directory_event);
    if (!changed_roots.empty()) {
      // Resolve again after starting the streams. A link or directory may
      // have changed while the streams were being updated. Reconcile the
      // streams again if their roots no longer match the current resolution.
      paths = resolve_watched_paths(paths);
      if (make_stream_roots(paths) != roots) {
        enqueue_stream_update_retry();
      }
    }
    update_vnode_watches(make_vnode_roots(paths));
    ready_ = !streams_.empty() || !vnode_watches_.empty();
    if (!ready()) {
      return;
    }

    for (size_t i = 0; i < paths.size(); ++i) {
      const auto& path = paths[i];
      // Keep the last resolution to detect path changes and match events
      // that were queued before the current resolution took effect.
      // For example, this process writes to "a/config" while "link" points
      // there, then "link" is retargeted to "b/config" before the OwnEvent
      // is handled. The previous resolution matches the write to "a/config".
      // Comparing the targets detects the retarget, so file_changed can still
      // report the contents of "b/config" despite the queued OwnEvent.
      const auto* previous = i < watched_paths_.size() ? &watched_paths_[i] : nullptr;
      // An initial read or a change in path resolution requires a fresh
      // snapshot. A symlink or a directory needed for ".." can change even
      // when the resolved target string stays the same.
      const bool path_changed = !previous || !path.same_resolution(*previous);
      // A file can move between streams when a link is retargeted. Use both
      // parents to catch retirement of the old stream and events queued on it.
      const auto root = path.target.parent_path().string();
      const auto previous_root = previous ? previous->target.parent_path().string() : std::string{};
      const bool root_changed = changed_roots.contains(root) || changed_roots.contains(previous_root);
      // Streams are recursive and their roots can overlap. Only use a batch
      // to classify changes for files assigned to its source stream before
      // or after this update.
      const bool from_file_stream = !event_root.empty() && (event_root == root || event_root == previous_root);
      // A dropped-event or root-change batch can omit the file's path.
      // Reread every affected file even if no event matches it.
      const bool rescan_file = force_restart && from_file_stream;
      const auto event_kind = from_file_stream ? classify_file_events(events, path, previous) : file_event_kind::none;
      // Own file writes still refresh the cache. An own directory event
      // alone can trigger an availability check while leaving any content
      // change for its file event.
      const bool has_content_event = event_kind == file_event_kind::own_file ||
                                     event_kind == file_event_kind::external_or_coalesced;
      // Suppress file_changed for a matching OwnEvent by default. If
      // another condition requires a read and there is no matching event,
      // allow notification because there is no writer attribution.
      const bool emit_body_signal = event_kind == file_event_kind::none ||
                                    event_kind == file_event_kind::external_or_coalesced;

      // A permission change along either resolution can affect readability
      // without changing the target, so check availability separately.
      const bool directory_attributes_changed = directory_event && directory_event->attributes_changed &&
                                                (path.passes_through(directory_event->directory) ||
                                                 (previous && previous->passes_through(directory_event->directory)));
      if (root_changed || path_changed || has_content_event || rescan_file) {
        // A link retarget changes which file the caller is monitoring, even
        // when a queued event marks a write to the old target as OwnEvent.
        const bool link_target_changed = previous && path.target != previous->target &&
                                         (!path.links.empty() || !previous->links.empty());
        refresh_watched_file(parameters_.files[i], path.target, file_refresh::contents_and_availability,
                             rescan_file || link_target_changed || emit_body_signal);
      } else if (directory_attributes_changed || event_kind == file_event_kind::own_directory) {
        // Leave content-only changes for a file event or a full rescan.
        refresh_watched_file(parameters_.files[i], path.target, file_refresh::availability_only, emit_body_signal);
      }
    }
    watched_paths_ = std::move(paths);
  }

  void emit_file_changed(const std::string& file_path,
                         file_body_ptr changed_file_body) {
    enqueue_to_dispatcher([this, file_path, changed_file_body] {
      notifications_(file_change_notification{file_path, changed_file_body});
    });
  }

  void emit_watched_file_availability_changed(const std::string& file_path,
                                              availability availability) {
    enqueue_to_dispatcher([this, file_path, availability] {
      notifications_(file_availability_notification{file_path, availability});
    });
  }

  void emit_error(std::string message) {
    enqueue_to_dispatcher([this, message = std::move(message)] {
      notifications_(error_notification{message});
    });
  }

  [[nodiscard]] static bool matches_file_event(const watched_path& watched,
                                               const fs_event& event) {
    const auto matches_path = [&](const std::filesystem::path& path) {
      if (path.empty()) {
        return false;
      }
      // An entire directory can be moved into place with its files already
      // present. FSEvents may report only the directory in that case.
      const bool scan_subtree = (event.flags & kFSEventStreamEventFlagMustScanSubDirs) ||
                                ((event.flags & kFSEventStreamEventFlagItemIsDir) &&
                                 (event.flags & (kFSEventStreamEventFlagItemCreated |
                                                 kFSEventStreamEventFlagItemRemoved |
                                                 kFSEventStreamEventFlagItemRenamed)));
      if (scan_subtree) {
        return file_monitor_impl::contains_path(event.path, path);
      }
      return path == event.path;
    };

    return matches_path(watched.target) || std::ranges::any_of(watched.links, matches_path);
  }

  [[nodiscard]] static file_event_kind classify_file_events(const std::vector<fs_event>& events,
                                                            const watched_path& path,
                                                            const watched_path* previous) {
    auto kind = file_event_kind::none;
    for (const auto& event : events) {
      if (!matches_file_event(path, event) && !(previous && matches_file_event(*previous, event))) {
        continue;
      }

      // A coalesced directory event may include changes from other processes.
      if ((event.flags & kFSEventStreamEventFlagMustScanSubDirs) ||
          !(event.flags & kFSEventStreamEventFlagOwnEvent)) {
        return file_event_kind::external_or_coalesced;
      }

      const bool directory_only = (event.flags & kFSEventStreamEventFlagItemIsDir) &&
                                  !(event.flags & (kFSEventStreamEventFlagItemIsFile |
                                                   kFSEventStreamEventFlagItemIsSymlink));
      // An own directory event attributes the directory change to this process.
      if (!directory_only) {
        kind = file_event_kind::own_file;
      } else if (kind == file_event_kind::none) {
        kind = file_event_kind::own_directory;
      }
    }
    return kind;
  }

  [[nodiscard]] std::vector<watched_path> resolve_watched_paths(const std::vector<watched_path>& previous_paths) const {
    std::vector<watched_path> paths;
    paths.reserve(parameters_.files.size());
    for (size_t i = 0; i < parameters_.files.size(); ++i) {
      auto path = file_monitor_impl::resolve_watched_path(parameters_.files[i]);
      if (i < previous_paths.size() && !path.unresolved_prefix.empty()) {
        for (const auto& link : previous_paths[i].links) {
          if (file_monitor_impl::contains_path(path.unresolved_prefix, link)) {
            // Keep watching a removed link's name until it reappears.
            path.links.push_back(link);
            path.waiting_for_link = true;
          }
        }
      }
      paths.push_back(std::move(path));
    }
    return paths;
  }

  [[nodiscard]] static std::optional<std::string> find_existing_directory(std::filesystem::path directory) {
    // Find an existing ancestor until the rest of the path is created.
    while (!directory.empty()) {
      std::error_code error_code;
      if (std::filesystem::is_directory(directory, error_code)) {
        return directory.string();
      }
      if (directory == directory.root_path()) {
        break;
      }
      directory = directory.parent_path();
    }
    return std::nullopt;
  }

  [[nodiscard]] static stream_directories make_stream_roots(const std::vector<watched_path>& paths) {
    stream_directories roots;
    for (const auto& path : paths) {
      const auto parent = path.target.parent_path();
      std::error_code error_code;
      if (!path.waiting_for_link && std::filesystem::is_directory(parent, error_code)) {
        roots.insert(parent.string());
      }
    }
    return roots;
  }

  [[nodiscard]] static vnode_directories make_vnode_roots(const std::vector<watched_path>& paths) {
    vnode_directories roots;
    const auto add_root = [&](const std::filesystem::path& directory, bool watch_entries) {
      if (auto root = find_existing_directory(directory)) {
        auto& flags = roots[*root];
        flags |= vnode_invalidation_flags | DISPATCH_VNODE_ATTRIB;
        // Entry changes matter for link parents and for ancestors waiting for
        // a missing directory. Ordinary writes inside a traversed directory do not.
        if (watch_entries || *root != directory) {
          flags |= DISPATCH_VNODE_WRITE;
        }

        // Moving an ancestor can invalidate the path without renaming the
        // directory's vnode. Losing search permission on an ancestor can also
        // make the file unreadable without changing its resolved path.
        for (auto ancestor = std::filesystem::path(*root).parent_path();
             ancestor != ancestor.root_path();
             ancestor = ancestor.parent_path()) {
          roots[ancestor.string()] |= vnode_invalidation_flags | DISPATCH_VNODE_ATTRIB;
        }
      }
    };
    for (const auto& path : paths) {
      if (!path.waiting_for_link) {
        add_root(path.target.parent_path(), false);
      }
      for (const auto& link : path.links) {
        add_root(link.parent_path(), true);
      }
      for (const auto& step : path.parent_steps) {
        add_root(step.path, false);
      }
    }
    return roots;
  }

  struct vnode_watch {
    dispatch_source_t source{};
    unsigned long flags{};

    ~vnode_watch() {
      if (source) {
        dispatch_source_cancel(source);
        dispatch_release(source);
      }
    }
  };

  void update_vnode_watches(const vnode_directories& roots) {
    std::erase_if(vnode_watches_, [&](const auto& entry) {
      return !roots.contains(entry.first);
    });

    for (const auto& [root, flags] : roots) {
      if (auto existing = vnode_watches_.find(root);
          existing != vnode_watches_.end() && existing->second->flags == flags) {
        continue;
      }

      // Keep the current watch until a replacement has been activated.
      // If permissions prevent reopening the directory, the existing
      // descriptor can still report when its permissions are restored.
      const auto watched_root = root;
      auto watch = std::make_shared<vnode_watch>();
      // Vnode monitoring requires permission to open the directory itself.
      // Search permission alone may allow access to a named file but is
      // insufficient to watch its parent when open returns EACCES.
      auto fd = ::open(root.c_str(), O_EVTONLY | O_DIRECTORY | O_CLOEXEC);
      if (fd < 0) {
        const auto error = errno;
        if (error == ENOENT || error == ENOTDIR) {
          // The directory disappeared or stopped being a directory
          // between choosing a vnode root and opening it.
          enqueue_stream_update_retry();
        } else {
          emit_error("Failed to open directory for vnode monitoring: " + watched_root);
        }
        continue;
      }
      auto source = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE,
                                           fd,
                                           flags,
                                           queue_);
      if (!source) {
        ::close(fd);
        emit_error("Failed to create vnode monitor for directory: " + watched_root);
        continue;
      }
      watch->source = source;
      watch->flags = flags;
      dispatch_source_set_cancel_handler(source, ^{
        ::close(fd);
      });

      // A cancelled watcher may still have work queued on either dispatcher.
      // Check its lifetime again before using the monitor on either queue.
      std::weak_ptr<vnode_watch> weak_watch = watch;
      const auto update = [this, weak_watch, watched_root](bool invalidated, bool attributes_changed) {
        if (weak_watch.expired()) {
          return;
        }
        enqueue_to_dispatcher([this, weak_watch, watched_root, invalidated, attributes_changed] {
          if (!weak_watch.expired()) {
            const std::filesystem::path directory(watched_root);
            if (invalidated) {
              std::erase_if(vnode_watches_, [&](const auto& watch) {
                return file_monitor_impl::contains_path(directory, std::filesystem::path(watch.first));
              });
            }
            update_stream({}, vnode_event{directory, invalidated, attributes_changed});
          }
        });
      };
      dispatch_source_set_event_handler(source, ^{
        const auto changes = dispatch_source_get_data(source);
        update(changes & vnode_invalidation_flags, changes & DISPATCH_VNODE_ATTRIB);
      });
      struct stat opened{};
      const bool opened_attributes_known = ::fstat(fd, &opened) == 0;
      const bool watch_attributes = flags & DISPATCH_VNODE_ATTRIB;
      dispatch_source_set_registration_handler(source, ^{
        // Check for replacement or a permission change before the watch was armed.
        struct stat current{};
        const bool invalidated = !opened_attributes_known ||
                                 ::stat(watched_root.c_str(), &current) != 0 ||
                                 opened.st_dev != current.st_dev ||
                                 opened.st_ino != current.st_ino;
        update(invalidated,
               watch_attributes && !invalidated &&
                   (opened.st_mode != current.st_mode ||
                    opened.st_uid != current.st_uid ||
                    opened.st_gid != current.st_gid));
      });
      dispatch_activate(source);
      vnode_watches_.insert_or_assign(root, std::move(watch));
    }
  }

  void refresh_watched_file(const std::string& file_path,
                            const std::filesystem::path& expected_target,
                            file_refresh refresh,
                            bool emit_body_signal) {
    file_body_ptr file_body;
    if (auto result = pqrs::filesystem::read_file(file_path, {.max_size = parameters_.max_file_size})) {
      file_body = result->get();
    }

    if (!emit_body_signal && file_monitor_impl::resolve_watched_path(file_path).target != expected_target) {
      // The notification decision applies to the target resolved before this
      // read. Reevaluate if the path now leads to a different file.
      enqueue_stream_update_retry();
      return;
    }

    const auto [cached, initial_read] = file_bodies_.try_emplace(file_path);
    const bool was_available = static_cast<bool>(cached->second);
    const bool is_available = static_cast<bool>(file_body);
    if (!initial_read && is_available == was_available &&
        (refresh == file_refresh::availability_only ||
         !is_available ||
         *cached->second == *file_body)) {
      return;
    }

    cached->second = file_body;
    if (is_available != was_available) {
      emit_watched_file_availability_changed(file_path,
                                             is_available ? availability::available : availability::unavailable);
    }
    if (emit_body_signal) {
      emit_file_changed(file_path, std::move(file_body));
    }
  }

  const parameters parameters_;
  dispatch_queue_t queue_{};
  std::atomic<bool> ready_{false};
  std::unordered_map<std::string, FSEventStreamRef> streams_;
  std::vector<watched_path> watched_paths_;
  std::unordered_map<std::string, std::shared_ptr<vnode_watch>> vnode_watches_;
  std::unordered_map<std::string, file_body_ptr> file_bodies_;
};
} // namespace pqrs::osx
