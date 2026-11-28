#include "scheduler.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include "common/protocol.h"  // SCHEDULING_FLAG_*
#include "log.h"

namespace alr {
namespace {

constexpr const char* kCgroupMount = "/sys/fs/cgroup";
constexpr size_t kMaxTreeProcesses = 8192;
constexpr int kBoostNice = -10;

const char* const kDefaultStopNames[] = {
    "init",   "systemd", "zygote", "zygote64", "app_process",
    "magisk", "magiskd", "su",     "daemonsu", "supersu",
};

bool is_numeric(const char* text) {
    if (text == nullptr || *text == '\0') return false;
    for (const char* p = text; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
    }
    return true;
}

bool read_text_file(const std::string& path, std::string& out) {
    std::ifstream stream(path);
    if (!stream.is_open()) return false;
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    out = buffer.str();
    return !stream.bad();
}

bool write_pid_to_file(const std::string& path, pid_t pid) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char text[32];
    int length = std::snprintf(text, sizeof(text), "%d\n", static_cast<int>(pid));
    if (length <= 0) {
        ::close(fd);
        return false;
    }
    ssize_t written = 0;
    while (written < length) {
        ssize_t n = ::write(fd, text + written, static_cast<size_t>(length - written));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        written += n;
    }
    ::close(fd);
    return written == length;
}

std::vector<std::string> default_stop_names() {
    std::vector<std::string> names;
    for (const char* name : kDefaultStopNames) names.emplace_back(name);
    return names;
}

}  // namespace

const char* Scheduler::policy_name(Policy policy) {
    switch (policy) {
        case Policy::Focused:
            return "focused";
        case Policy::Session:
            return "session";
        case Policy::Off:
        default:
            return "off";
    }
}

Scheduler::Policy Scheduler::parse_policy(const std::string& text, bool& ok) {
    ok = true;
    if (text == "off") return Policy::Off;
    if (text == "focused") return Policy::Focused;
    if (text == "session") return Policy::Session;
    ok = false;
    return Policy::Off;
}

Scheduler::Scheduler() {
    const char* env = std::getenv("ALR_TOPAPP_CGROUP");
    cgroup_root_ = (env != nullptr && *env != '\0') ? env : kCgroupMount;
    stop_names_ = default_stop_names();
}

Scheduler::~Scheduler() { restore_all(); }

void Scheduler::set_policy(Policy policy, const std::vector<std::string>& stop_names) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!stop_names.empty()) stop_names_ = stop_names;
    if (policy_ == policy) return;
    restore_all_locked();
    policy_ = policy;
    session_active_ = false;
    target_pid_ = 0;
    promoted_.clear();
    logf("foreground scheduling: policy=%s cgroup=%s", policy_name(policy_),
         target_cgroup_file().c_str());
}

Scheduler::Policy Scheduler::policy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return policy_;
}

std::string Scheduler::target_cgroup_file() const {
    std::string root = cgroup_root_;
    if (root.size() > 7 && root.compare(root.size() - 7, 7, ".procs") == 0) return root;
    if (root.size() > 12 && root.compare(root.size() - 12, 12, "cgroup.procs") == 0)
        return root;
    while (!root.empty() && root.back() == '/') root.pop_back();
    if (root.empty()) root = kCgroupMount;
    return root + "/cgroup.procs";
}

bool Scheduler::read_process_comm(pid_t pid, std::string& comm) const {
    return read_text_file("/proc/" + std::to_string(static_cast<int>(pid)) + "/comm", comm);
}

bool Scheduler::read_process_ppid(pid_t pid, pid_t& ppid) const {
    std::string stat;
    if (!read_text_file("/proc/" + std::to_string(static_cast<int>(pid)) + "/stat", stat))
        return false;
    /* The comm field may contain spaces and parentheses; find the last ')'. */
    const size_t close = stat.rfind(')');
    if (close == std::string::npos) return false;
    const char* rest = stat.c_str() + close + 1;
    char state = 0;
    int parent = 0;
    if (std::sscanf(rest, " %c %d", &state, &parent) != 2) return false;
    (void)state;
    ppid = static_cast<pid_t>(parent);
    return true;
}

bool Scheduler::read_process_cgroup(pid_t pid, std::string& relative_path) const {
    std::string content;
    if (!read_text_file("/proc/" + std::to_string(static_cast<int>(pid)) + "/cgroup",
                        content))
        return false;
    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
        if (line.compare(0, 3, "0::") == 0) {
            relative_path = line.substr(3);
            return true;
        }
    }
    return false;
}

pid_t Scheduler::session_root(pid_t pid) const {
    pid_t current = pid;
    std::set<pid_t> visited;
    for (int depth = 0; depth < 64; ++depth) {
        if (current <= 0 || visited.count(current) != 0) return pid;
        visited.insert(current);
        std::string comm;
        if (read_process_comm(current, comm)) {
            comm = comm.substr(0, comm.find('\n'));
            for (const std::string& stop : stop_names_) {
                if (comm == stop) return current;
            }
        }
        pid_t parent = 0;
        if (!read_process_ppid(current, parent)) return current;
        if (parent <= 1 || parent == current) return current;
        current = parent;
    }
    return current;
}

std::vector<pid_t> Scheduler::process_subtree(pid_t root) const {
    std::vector<pid_t> result;
    if (root <= 0) return result;

    /* Build a parent -> children map by scanning /proc. */
    std::multimap<pid_t, pid_t> children;
    DIR* dir = ::opendir("/proc");
    if (dir == nullptr) {
        result.push_back(root);
        return result;
    }
    struct dirent* entry;
    while ((entry = ::readdir(dir)) != nullptr) {
        if (!is_numeric(entry->d_name)) continue;
        const pid_t process = static_cast<pid_t>(std::atoi(entry->d_name));
        pid_t parent = 0;
        if (!read_process_ppid(process, parent)) continue;
        children.emplace(parent, process);
    }
    ::closedir(dir);

    std::deque<pid_t> queue;
    queue.push_back(root);
    std::set<pid_t> seen;
    while (!queue.empty() && result.size() < kMaxTreeProcesses) {
        const pid_t process = queue.front();
        queue.pop_front();
        if (!seen.insert(process).second) continue;
        result.push_back(process);
        auto range = children.equal_range(process);
        for (auto it = range.first; it != range.second; ++it) queue.push_back(it->second);
    }
    return result;
}

bool Scheduler::promote_one_locked(pid_t pid) {
    for (const Promoted& entry : promoted_) {
        if (entry.pid == pid) return true;
    }
    std::string previous_relative;
    if (!read_process_cgroup(pid, previous_relative)) return false;

    Promoted entry;
    entry.pid = pid;
    if (write_pid_to_file(target_cgroup_file(), pid)) {
        entry.via_cgroup = true;
        if (previous_relative.empty() || previous_relative == "/") {
            entry.previous_cgroup = kCgroupMount + std::string("/cgroup.procs");
        } else {
            entry.previous_cgroup = kCgroupMount + previous_relative + "/cgroup.procs";
        }
        promoted_.push_back(entry);
        return true;
    }

    if (!warned_cgroup_) {
        warned_cgroup_ = true;
        logf("foreground scheduling: cannot write %s (%s); falling back to setpriority()",
             target_cgroup_file().c_str(), std::strerror(errno));
    }

    errno = 0;
    const int current_nice = ::getpriority(PRIO_PROCESS, pid);
    if (current_nice == -1 && errno != 0) return false;
    if (::setpriority(PRIO_PROCESS, pid, kBoostNice) != 0) {
        if (!warned_nice_) {
            warned_nice_ = true;
            logf("foreground scheduling: setpriority(%d) failed (%s); foreground boost "
                 "is unavailable without CAP_SYS_NICE",
                 static_cast<int>(pid), std::strerror(errno));
        }
        return false;
    }
    entry.via_cgroup = false;
    entry.previous_nice = current_nice;
    promoted_.push_back(entry);
    return true;
}

void Scheduler::promote_locked(pid_t pid, bool set_tree) {
    if (pid <= 0) return;
    if (set_tree) {
        std::vector<pid_t> processes = process_subtree(pid);
        for (pid_t process : processes) promote_one_locked(process);
    } else {
        promote_one_locked(pid);
    }
}

void Scheduler::restore_all_locked() {
    for (auto it = promoted_.rbegin(); it != promoted_.rend(); ++it) {
        if (it->via_cgroup) {
            if (!it->previous_cgroup.empty())
                write_pid_to_file(it->previous_cgroup, it->pid);
        } else {
            ::setpriority(PRIO_PROCESS, it->pid, it->previous_nice);
        }
    }
    if (!promoted_.empty()) vlogf("foreground scheduling: restored %zu pid(s)", promoted_.size());
    promoted_.clear();
    session_active_ = false;
}

void Scheduler::on_scheduling(pid_t pid, uint8_t flags) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (policy_ == Policy::Off) return;
    const bool on = (flags & SCHEDULING_FLAG_ON) != 0;
    const bool set_tree = (flags & SCHEDULING_FLAG_SETTREE) != 0;

    if (policy_ == Policy::Focused) {
        if (on) {
            if (pid <= 0) return;
            if (target_pid_ == pid && !promoted_.empty()) return;
            restore_all_locked();
            promote_locked(pid, set_tree);
            target_pid_ = pid;
            vlogf("foreground scheduling: focused pid %d (%zu promoted)", static_cast<int>(pid),
                  promoted_.size());
        } else {
            if (target_pid_ == 0 || target_pid_ == pid) {
                restore_all_locked();
                target_pid_ = 0;
            }
        }
        return;
    }

    if (policy_ == Policy::Session) {
        if (on) {
            if (session_active_) return;
            const pid_t root = session_root(pid);
            promote_locked(root, true);
            session_active_ = true;
            target_pid_ = pid;
            logf("foreground scheduling: promoted session tree rooted at pid %d (%zu pids)",
                 static_cast<int>(root), promoted_.size());
        } else {
            if (session_active_) {
                restore_all_locked();
                target_pid_ = 0;
            }
        }
    }
}

void Scheduler::restore_all() {
    std::lock_guard<std::mutex> lock(mutex_);
    restore_all_locked();
    target_pid_ = 0;
}

std::string Scheduler::describe() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::string("policy=") + policy_name(policy_) +
           " promoted=" + std::to_string(promoted_.size()) +
           " cgroup=" + target_cgroup_file();
}

}  // namespace alr
