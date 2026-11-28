/*
 * Foreground scheduling on the bridge host.
 *
 * The compositor reports the focused PID (in the producer's PID namespace) via
 * Anland v3 OUTPUT_TYPE_SCHEDULING events. Depending on the policy chosen over
 * the TCP settings channel:
 *
 *   off      ignore scheduling events
 *   focused  move the reported PID (its subtree when SCHEDULING_FLAG_SETTREE is
 *            set) into the top-app cgroup; restore the previous set on focus
 *            loss
 *   session  promote the whole producer session tree once (the PPID walk stops
 *            at a name from the `stops=` list, mirroring the original settopapp
 *            helper), restore once on focus loss / disconnect
 *
 * PIDs are written to a cgroup v2 `cgroup.procs` file under
 * ALR_TOPAPP_CGROUP (default /sys/fs/cgroup). If the write is not permitted
 * (the common unprivileged case) the scheduler falls back to setpriority() and
 * logs once. It never throws and never crashes on missing processes.
 */
#ifndef ALR_SCHEDULER_H
#define ALR_SCHEDULER_H

#include <sys/types.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace alr {

class Scheduler {
public:
    enum class Policy {
        Off,
        Focused,
        Session,
    };

    static const char* policy_name(Policy policy);
    static Policy parse_policy(const std::string& text, bool& ok);

    Scheduler();
    ~Scheduler();

    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    void set_policy(Policy policy, const std::vector<std::string>& stop_names);
    Policy policy() const;

    /* Called from the Anland output-event thread. */
    void on_scheduling(pid_t pid, uint8_t flags);

    /* Restore every promoted PID (disconnect / shutdown). */
    void restore_all();

    std::string describe() const;

private:
    struct Promoted {
        pid_t pid = 0;
        bool via_cgroup = false;
        std::string previous_cgroup;
        int previous_nice = 0;
    };

    void restore_all_locked();
    void promote_locked(pid_t pid, bool set_tree);
    bool promote_one_locked(pid_t pid);
    bool read_process_comm(pid_t pid, std::string& comm) const;
    bool read_process_ppid(pid_t pid, pid_t& ppid) const;
    bool read_process_cgroup(pid_t pid, std::string& relative_path) const;
    pid_t session_root(pid_t pid) const;
    std::vector<pid_t> process_subtree(pid_t root) const;
    std::string target_cgroup_file() const;

    mutable std::mutex mutex_;
    Policy policy_ = Policy::Off;
    std::vector<std::string> stop_names_;
    std::vector<Promoted> promoted_;
    pid_t target_pid_ = 0;
    bool session_active_ = false;
    bool warned_cgroup_ = false;
    bool warned_nice_ = false;
    std::string cgroup_root_;
};

}  // namespace alr

#endif  // ALR_SCHEDULER_H
