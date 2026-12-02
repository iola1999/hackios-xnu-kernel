/* Work cancellation shares lx_lock and the timer and queue state in lx_base.c. */
static bool
work_cancel_queued_locked(struct lx_workqueue *queue, struct work_struct *work)
{
	for (unsigned i = 0; i < queue->count; i++) {
		if (queue->waiting[(queue->first + i) % nitems(queue->waiting)] == work) {
			for (; i + 1 < queue->count; i++) {
				queue->waiting[(queue->first + i) % nitems(queue->waiting)] =
				    queue->waiting[(queue->first + i + 1) % nitems(queue->waiting)];
			}
			queue->count--;
			atomic_set(&work->state, WORK_IDLE);
			return (true);
		}
	}
	return (false);
}

static bool
work_cancel(struct work_struct *work, bool sync)
{
	bool pending = false;

	lx_os_lock();
	if (work->work_queue != NULL) {
		struct lx_workqueue *queue = __containerof(work->work_queue, struct lx_workqueue, shown);
		bool self = queue->thread == lx_os_thread_self();

		if (atomic_read(&work->state) == WORK_CANCELING && sync && !self) {
			while (atomic_read(&work->state) == WORK_CANCELING) {
				lx_os_sleep(work, SLICE_NS);
			}
		} else if (atomic_read(&work->state) != WORK_CANCELING) {
			pending = work_cancel_timer_locked(work) || work_cancel_queued_locked(queue, work);
			if (sync && queue->running == work && !self) {
				/* The condition wait drops lx_lock so the worker can complete. */
				atomic_set(&work->state, WORK_CANCELING);
				while (queue->running == work) {
					lx_os_sleep(&queue->running, SLICE_NS);
				}
				atomic_set(&work->state, WORK_IDLE);
				lx_os_wakeup(work);
			}
		}
	}
	lx_os_unlock();
	return (pending);
}

bool
linux_cancel_work_sync(struct work_struct *work)
{
	return (work_cancel(work, true));
}

bool
linux_cancel_delayed_work(struct delayed_work *dwork)
{
	return (work_cancel(&dwork->work, false));
}

bool
linux_cancel_delayed_work_sync(struct delayed_work *dwork)
{
	return (work_cancel(&dwork->work, true));
}
