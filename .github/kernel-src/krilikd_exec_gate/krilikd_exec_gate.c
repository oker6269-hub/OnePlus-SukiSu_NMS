// SPDX-License-Identifier: GPL-2.0-only
/*
 * krilikd_exec_gate.c - opt-in, fail-safe post-exec hold for a root monitor
 *
 * Lets one connected root monitor (the KriZygisk daemon) learn that a watched
 * binary - normally /system/bin/app_process64 - has just been exec'd and hold
 * that task, before it executes a single user-space instruction, until the
 * monitor releases it.  The monitor therefore does not need to ptrace init
 * for the whole boot to catch Zygote.
 *
 * Fail-safe by construction:
 *   - nothing is gated unless a monitor holds /dev/krilikd_exec_gate open
 *     (one opener, CAP_SYS_ADMIN) and has armed the gate;
 *   - a gated task waits at most KXG_TIMEOUT_MS (killable) and then runs;
 *   - closing the device (including monitor death) disarms the gate, forgets
 *     the watch list and releases every held task;
 *   - more than KXG_SAFEMODE_MAX_GATED counted execs inside
 *     KXG_SAFEMODE_WINDOW_MS trip a one-way safe mode for the rest of the
 *     boot: every held task is released and nothing is gated again.  An exec
 *     counts when init (PID 1) started it - a Zygote (re)start - or when the
 *     monitor let it hit the hold timeout; a watched binary run again by
 *     another process and released in time by the monitor does not count;
 *   - an allocation, task_work or event-queue failure in the exec path means
 *     "do not gate": the process simply runs.
 *
 * Built-in only (bool Kconfig): no EXPORT_SYMBOL, no module parameters, no
 * debugfs/procfs, no change to any shared type, so the GKI KMI and its symbol
 * CRCs are untouched.
 *
 * Protocol (one command per write, one line per read) - see
 * docs/krilikd-exec-gate.md in the KRILIKD build project:
 *   write: "watch <abs path>\n", "clear\n", "arm\n", "disarm\n",
 *          "release <pid>\n", "status\n", "version <n>\n"
 *   read:  "exec <pid> <index>\n", "safemode\n",
 *          "status armed=<0|1> safemode=<0|1> gated=<n> timeouts=<n> watched=<n>\n"
 */

#define pr_fmt(fmt) "krilikd_exec_gate: " fmt

#include <linux/atomic.h>
#include <linux/binfmts.h>
#include <linux/capability.h>
#include <linux/completion.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/task_work.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <trace/events/sched.h>

#define KXG_NAME		"krilikd_exec_gate"
#define KXG_MAX_WATCH		8
#define KXG_PATH_MAX		128	/* 127 bytes + NUL */
#define KXG_TIMEOUT_MS		3000
#define KXG_SAFEMODE_WINDOW_MS	60000	/* 60 s sliding window */
#define KXG_SAFEMODE_MAX_GATED	5	/* the 6th gate inside the window trips */
#define KXG_MAX_EVENTS		16
#define KXG_CMD_MAX		256
#define KXG_LINE_MAX		128
#define KXG_PROTO		1	/* "version <n>" accepts 1..KXG_PROTO */

/*
 * One record per gated exec.  Two references while gated: one owned by the
 * task_work (dropped when the callback ends) and one owned by the gate while
 * the record is on kxg_pending (dropped by whoever unlinks it: the monitor's
 * "release", close(), safe mode, or the task itself after a timeout/kill).
 * rec->node is only touched under kxg_lock; list_empty(&rec->node) therefore
 * means "no longer owned by the gate".
 */
struct kxg_rec {
	struct callback_head work;
	struct list_head node;
	struct completion done;
	refcount_t refs;
	pid_t pid;
	bool charged;	/* already counted towards safe mode */
};

enum kxg_kind {
	KXG_NONE,
	KXG_STATUS,
	KXG_SAFEMODE,
	KXG_EXEC,
};

struct kxg_event {
	pid_t pid;
	unsigned int index;
};

/* Serialises process-context commands and reads of the single opener. */
static DEFINE_MUTEX(kxg_mutex);
/* Protects everything below, which the exec probe (atomic context) touches. */
static DEFINE_SPINLOCK(kxg_lock);
static DECLARE_WAIT_QUEUE_HEAD(kxg_read_wq);
static atomic_t kxg_opened = ATOMIC_INIT(0);

static LIST_HEAD(kxg_pending);
static char kxg_watch[KXG_MAX_WATCH][KXG_PATH_MAX];
static unsigned int kxg_nwatch;
static bool kxg_armed;
static bool kxg_safemode;
static bool kxg_status_pending;
static bool kxg_safemode_notify;
static struct kxg_event kxg_events[KXG_MAX_EVENTS];
static unsigned int kxg_ev_head;
static unsigned int kxg_ev_count;
static unsigned long kxg_window[KXG_SAFEMODE_MAX_GATED];
static unsigned int kxg_window_pos;
static unsigned int kxg_window_count;
static unsigned long kxg_gated;
static unsigned long kxg_timeouts;

/*
 * Safe-mode accounting.  Charge one exec at @now to the sliding window.
 * Returns true, without recording it, when the window already holds
 * KXG_SAFEMODE_MAX_GATED charges younger than KXG_SAFEMODE_WINDOW_MS: this
 * charge is one too many and the caller trips safe mode.  Pure bookkeeping,
 * no locking of its own: the caller holds kxg_lock.
 */
static bool kxg_charge_locked(unsigned long now)
{
	if (kxg_window_count == KXG_SAFEMODE_MAX_GATED &&
	    time_before(now, kxg_window[kxg_window_pos] +
			     msecs_to_jiffies(KXG_SAFEMODE_WINDOW_MS)))
		return true;
	kxg_window[kxg_window_pos] = now;
	kxg_window_pos = (kxg_window_pos + 1) % KXG_SAFEMODE_MAX_GATED;
	if (kxg_window_count < KXG_SAFEMODE_MAX_GATED)
		kxg_window_count++;
	return false;
}

/*
 * Which gated execs count towards safe mode: one whose parent is init - the
 * way Zygote is (re)started - is charged as soon as it is gated; any other is
 * charged only if the monitor lets it run into the hold timeout.  A watched
 * binary that another process runs again (a shell tool, a Zygisk helper) and
 * that the monitor releases in time therefore never trips safe mode, while a
 * Zygote crash loop or a monitor that stopped answering still does.
 */
static bool kxg_charge_at_exec(bool parent_is_init)
{
	return parent_is_init;
}

static bool kxg_charge_at_timeout(bool charged, bool timed_out)
{
	return timed_out && !charged;
}

static void kxg_put(struct kxg_rec *rec)
{
	if (refcount_dec_and_test(&rec->refs))
		kfree(rec);
}

/* Caller holds kxg_lock and has unlinked nothing yet. */
static void kxg_release_all_locked(void)
{
	struct kxg_rec *rec, *tmp;

	list_for_each_entry_safe(rec, tmp, &kxg_pending, node) {
		list_del_init(&rec->node);
		complete_all(&rec->done);
		kxg_put(rec);	/* the gate's reference; the task_work keeps its own */
	}
}

/* Caller holds kxg_lock: switch the gate off for the rest of the boot. */
static void kxg_trip_locked(void)
{
	kxg_safemode = true;
	kxg_armed = false;
	kxg_safemode_notify = true;
	kxg_release_all_locked();
}

static void kxg_tripped(void)
{
	pr_warn("more than %d counted gated execs within %d s: safe mode for the rest of this boot, all held tasks released\n",
		KXG_SAFEMODE_MAX_GATED, KXG_SAFEMODE_WINDOW_MS / 1000);
	wake_up_interruptible(&kxg_read_wq);
}

/* Runs in the exec'd task before it returns to user space; may sleep. */
static void kxg_task_work(struct callback_head *head)
{
	struct kxg_rec *rec = container_of(head, struct kxg_rec, work);
	bool timed_out = false;
	bool tripped = false;
	bool owned = false;
	long left;

	left = wait_for_completion_killable_timeout(&rec->done,
						    msecs_to_jiffies(KXG_TIMEOUT_MS));

	spin_lock(&kxg_lock);
	if (!list_empty(&rec->node)) {
		/* Nobody released it: timeout or fatal signal. */
		list_del_init(&rec->node);
		owned = true;
		if (left == 0) {
			timed_out = true;
			kxg_timeouts++;
		}
		/* The monitor did not answer: this exec counts after all. */
		if (kxg_charge_at_timeout(rec->charged, timed_out) && !kxg_safemode &&
		    kxg_charge_locked(jiffies)) {
			kxg_trip_locked();
			tripped = true;
		}
	}
	spin_unlock(&kxg_lock);

	if (timed_out)
		pr_warn_ratelimited("pid %d not released within %d ms; continuing\n",
				    rec->pid, KXG_TIMEOUT_MS);
	if (tripped)
		kxg_tripped();
	if (owned)
		kxg_put(rec);	/* the gate's reference */
	kxg_put(rec);		/* the task_work's reference */
}

static int kxg_match_locked(const char *name)
{
	unsigned int i;

	for (i = 0; i < kxg_nwatch; i++)
		if (!strcmp(kxg_watch[i], name))
			return i;
	return -1;
}

/*
 * sched_process_exec probe.  Called from exec_binprm() in the context of the
 * task that has just exec'd (p == current), with preemption disabled: it
 * must not sleep.
 */
static void kxg_probe(void *data, struct task_struct *p, pid_t old_pid,
		      struct linux_binprm *bprm)
{
	struct task_struct *parent;
	char pcomm[TASK_COMM_LEN];
	struct kxg_rec *rec;
	const char *name;
	bool queued = false;
	bool tripped = false;
	bool counted;
	pid_t ppid;
	pid_t pid;
	int index;

	if (!READ_ONCE(kxg_armed) || p != current || !bprm)
		return;
	name = bprm->filename;
	if (!name || name[0] != '/')
		return;

	spin_lock(&kxg_lock);
	index = (kxg_armed && !kxg_safemode) ? kxg_match_locked(name) : -1;
	spin_unlock(&kxg_lock);
	if (index < 0)
		return;

	rec = kzalloc(sizeof(*rec), GFP_ATOMIC | __GFP_NOWARN);
	if (!rec)
		return;
	INIT_LIST_HEAD(&rec->node);
	init_completion(&rec->done);
	refcount_set(&rec->refs, 2);
	pid = task_pid_nr(p);
	rec->pid = pid;

	/* Who started it: init for a Zygote (re)start, anything else otherwise. */
	rcu_read_lock();
	parent = rcu_dereference(p->real_parent);
	ppid = task_tgid_nr(parent);
	strscpy(pcomm, parent->comm, sizeof(pcomm));
	rcu_read_unlock();
	counted = kxg_charge_at_exec(ppid == 1);

	init_task_work(&rec->work, kxg_task_work);
	if (task_work_add(p, &rec->work, TWA_RESUME)) {
		kfree(rec);
		return;
	}
	/*
	 * The callback now owns one reference.  It can only run in this task,
	 * later, on the way back to user space, so nothing races with us here.
	 */

	spin_lock(&kxg_lock);
	if (!kxg_armed || kxg_safemode || kxg_match_locked(name) != index) {
		/* Disarmed, closed or reconfigured meanwhile: do not gate. */
	} else if (kxg_ev_count == KXG_MAX_EVENTS) {
		/* Never hold a task the monitor cannot be told about. */
	} else if (counted && kxg_charge_locked(jiffies)) {
		kxg_trip_locked();
		tripped = true;
	} else {
		struct kxg_event *ev;

		rec->charged = counted;
		kxg_gated++;
		list_add_tail(&rec->node, &kxg_pending);
		ev = &kxg_events[(kxg_ev_head + kxg_ev_count) % KXG_MAX_EVENTS];
		ev->pid = rec->pid;
		ev->index = index;
		kxg_ev_count++;
		queued = true;
	}
	spin_unlock(&kxg_lock);

	if (!queued) {
		/* Let the callback return at once and drop the gate's reference. */
		complete_all(&rec->done);
		kxg_put(rec);
	}
	if (queued) {
		pr_info_ratelimited("gated pid %d (%s), parent %d (%s), path %d, %s\n",
				    pid, p->comm, ppid, pcomm, index,
				    counted ? "counted" : "counted only on timeout");
		wake_up_interruptible(&kxg_read_wq);
	} else if (tripped) {
		pr_info_ratelimited("safe mode tripped by pid %d (%s), parent %d (%s)\n",
				    pid, p->comm, ppid, pcomm);
		kxg_tripped();
	}
}

static bool kxg_readable(void)
{
	return READ_ONCE(kxg_status_pending) || READ_ONCE(kxg_safemode_notify) ||
	       READ_ONCE(kxg_ev_count) != 0;
}

/* Format the next line without consuming it. Caller holds kxg_lock. */
static enum kxg_kind kxg_peek_locked(char *line, size_t size, int *len)
{
	if (kxg_status_pending) {
		*len = scnprintf(line, size,
				 "status armed=%d safemode=%d gated=%lu timeouts=%lu watched=%u\n",
				 kxg_armed ? 1 : 0, kxg_safemode ? 1 : 0,
				 kxg_gated, kxg_timeouts, kxg_nwatch);
		return KXG_STATUS;
	}
	if (kxg_safemode_notify) {
		*len = scnprintf(line, size, "safemode\n");
		return KXG_SAFEMODE;
	}
	if (kxg_ev_count) {
		const struct kxg_event *ev = &kxg_events[kxg_ev_head];

		*len = scnprintf(line, size, "exec %d %u\n", ev->pid, ev->index);
		return KXG_EXEC;
	}
	return KXG_NONE;
}

/* Consume what kxg_peek_locked() returned. Caller holds kxg_lock. */
static void kxg_pop_locked(enum kxg_kind kind)
{
	switch (kind) {
	case KXG_STATUS:
		kxg_status_pending = false;
		break;
	case KXG_SAFEMODE:
		kxg_safemode_notify = false;
		break;
	case KXG_EXEC:
		if (kxg_ev_count) {
			kxg_ev_head = (kxg_ev_head + 1) % KXG_MAX_EVENTS;
			kxg_ev_count--;
		}
		break;
	case KXG_NONE:
		break;
	}
}

static ssize_t kxg_read(struct file *file, char __user *buf, size_t count,
			loff_t *ppos)
{
	char line[KXG_LINE_MAX];
	enum kxg_kind kind;
	ssize_t ret;
	int len = 0;

	if (!count)
		return 0;

	for (;;) {
		if (mutex_lock_interruptible(&kxg_mutex))
			return -ERESTARTSYS;
		spin_lock(&kxg_lock);
		kind = kxg_peek_locked(line, sizeof(line), &len);
		spin_unlock(&kxg_lock);
		if (kind != KXG_NONE)
			break;
		mutex_unlock(&kxg_mutex);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(kxg_read_wq, kxg_readable()))
			return -ERESTARTSYS;
	}

	if (count < (size_t)len) {
		ret = -EINVAL;		/* buffer too small: keep the line queued */
	} else if (copy_to_user(buf, line, len)) {
		ret = -EFAULT;		/* keep the line queued */
	} else {
		spin_lock(&kxg_lock);
		kxg_pop_locked(kind);
		spin_unlock(&kxg_lock);
		ret = len;
	}
	mutex_unlock(&kxg_mutex);
	return ret;
}

static bool kxg_path_ok(const char *path, size_t len)
{
	size_t i;

	if (len < 2 || path[0] != '/')
		return false;
	for (i = 0; i < len; i++)
		if ((unsigned char)path[i] < 0x20 || path[i] == 0x7f)
			return false;
	return true;
}

static int kxg_cmd_watch(const char *path)
{
	size_t len = strlen(path);
	int ret = 0;

	if (len >= KXG_PATH_MAX)
		return -ENAMETOOLONG;
	if (!kxg_path_ok(path, len))
		return -EINVAL;

	spin_lock(&kxg_lock);
	if (kxg_match_locked(path) >= 0) {
		ret = 0;			/* already watched: idempotent */
	} else if (kxg_nwatch == KXG_MAX_WATCH) {
		ret = -ENOSPC;
	} else {
		strscpy(kxg_watch[kxg_nwatch], path, KXG_PATH_MAX);
		kxg_nwatch++;
	}
	spin_unlock(&kxg_lock);
	return ret;
}

static int kxg_cmd_release(const char *arg)
{
	struct kxg_rec *rec;
	int ret = -ESRCH;
	int pid;

	if (kstrtoint(arg, 10, &pid) || pid <= 0)
		return -EINVAL;

	spin_lock(&kxg_lock);
	list_for_each_entry(rec, &kxg_pending, node) {
		if (rec->pid == pid) {
			list_del_init(&rec->node);
			complete_all(&rec->done);
			kxg_put(rec);	/* the gate's reference */
			ret = 0;
			break;
		}
	}
	spin_unlock(&kxg_lock);
	return ret;
}

/*
 * "version <n>": the monitor states the protocol it speaks.  0 when this gate
 * speaks it too, EPROTONOSUPPORT when not.  A gate from before this command
 * answers EINVAL, which a monitor reads as protocol 1 without the command.
 */
static int kxg_cmd_version(const char *arg)
{
	unsigned int v;

	if (kstrtouint(arg, 10, &v))
		return -EINVAL;
	return (v >= 1 && v <= KXG_PROTO) ? 0 : -EPROTONOSUPPORT;
}

/* Caller holds kxg_mutex. */
static int kxg_command(const char *cmd)
{
	int ret = 0;

	if (!strcmp(cmd, "arm")) {
		spin_lock(&kxg_lock);
		if (kxg_safemode)
			ret = -EPERM;
		else
			kxg_armed = true;
		spin_unlock(&kxg_lock);
	} else if (!strcmp(cmd, "disarm")) {
		spin_lock(&kxg_lock);
		kxg_armed = false;
		spin_unlock(&kxg_lock);
	} else if (!strcmp(cmd, "clear")) {
		spin_lock(&kxg_lock);
		kxg_nwatch = 0;
		memset(kxg_watch, 0, sizeof(kxg_watch));
		spin_unlock(&kxg_lock);
	} else if (!strcmp(cmd, "status")) {
		spin_lock(&kxg_lock);
		kxg_status_pending = true;
		spin_unlock(&kxg_lock);
		wake_up_interruptible(&kxg_read_wq);
	} else if (!strncmp(cmd, "watch ", 6)) {
		ret = kxg_cmd_watch(cmd + 6);
	} else if (!strncmp(cmd, "release ", 8)) {
		ret = kxg_cmd_release(cmd + 8);
	} else if (!strncmp(cmd, "version ", 8)) {
		ret = kxg_cmd_version(cmd + 8);
	} else {
		ret = -EINVAL;
	}
	return ret;
}

static ssize_t kxg_write(struct file *file, const char __user *buf,
			 size_t count, loff_t *ppos)
{
	char cmd[KXG_CMD_MAX];
	size_t len = count;
	int ret;

	if (!count)
		return 0;
	if (count >= sizeof(cmd))
		return -EINVAL;
	if (copy_from_user(cmd, buf, count))
		return -EFAULT;
	cmd[len] = '\0';
	if (cmd[len - 1] == '\n')
		cmd[--len] = '\0';
	if (strlen(cmd) != len)
		return -EINVAL;		/* embedded NUL or second line */

	if (mutex_lock_interruptible(&kxg_mutex))
		return -ERESTARTSYS;
	ret = kxg_command(cmd);
	mutex_unlock(&kxg_mutex);
	return ret ? ret : (ssize_t)count;
}

static __poll_t kxg_poll(struct file *file, poll_table *wait)
{
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(file, &kxg_read_wq, wait);
	if (kxg_readable())
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static int kxg_open(struct inode *inode, struct file *file)
{
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (atomic_cmpxchg(&kxg_opened, 0, 1) != 0)
		return -EBUSY;
	return stream_open(inode, file);
}

/* Last close of the opener's file, including monitor death: fail open. */
static int kxg_release(struct inode *inode, struct file *file)
{
	mutex_lock(&kxg_mutex);
	spin_lock(&kxg_lock);
	kxg_armed = false;
	kxg_nwatch = 0;
	memset(kxg_watch, 0, sizeof(kxg_watch));
	kxg_status_pending = false;
	kxg_safemode_notify = false;
	kxg_ev_head = 0;
	kxg_ev_count = 0;
	kxg_release_all_locked();
	spin_unlock(&kxg_lock);
	mutex_unlock(&kxg_mutex);
	atomic_set_release(&kxg_opened, 0);
	return 0;
}

static const struct file_operations kxg_fops = {
	.owner		= THIS_MODULE,
	.open		= kxg_open,
	.release	= kxg_release,
	.read		= kxg_read,
	.write		= kxg_write,
	.poll		= kxg_poll,
	.llseek		= noop_llseek,
};

static struct miscdevice kxg_dev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= KXG_NAME,
	.fops	= &kxg_fops,
	.mode	= 0600,
};

static int __init kxg_init(void)
{
	int ret;

	ret = misc_register(&kxg_dev);
	if (ret) {
		pr_err("misc_register failed: %d\n", ret);
		return ret;
	}
	ret = register_trace_sched_process_exec(kxg_probe, NULL);
	if (ret) {
		pr_err("cannot attach to sched_process_exec: %d; gate disabled\n", ret);
		misc_deregister(&kxg_dev);
		return ret;
	}
	pr_info("ready: /dev/%s, disarmed until a monitor arms it (hold limit %d ms)\n",
		KXG_NAME, KXG_TIMEOUT_MS);
	return 0;
}
late_initcall(kxg_init);
