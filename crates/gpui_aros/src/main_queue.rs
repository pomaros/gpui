// SPDX-License-Identifier: MIT
// Copyright (c) 2026 John Knipper

//! The main-thread run queue and its end-of-life rule.
//!
//! Foreground runnables wrap `!Send` futures. GPUI checks that a local task's
//! future is dropped on the thread that spawned it and panics otherwise, so
//! the queue must never drop one elsewhere.
//!
//! After the run loop has stopped pumping (`close`), nothing will run a
//! foreground runnable again, yet other threads still schedule them: a thread
//! the dispatcher does not own wakes a task, drops a `Task` handle (which
//! schedules the runnable so its future gets dropped), or drops the last
//! waker. So does the owner itself, when the application is destroyed. Such a
//! runnable is leaked, as GPUI's Linux and Windows backends do. It may not be
//! dropped, not even on the owner: `push` runs inside a wake, whose caller may
//! hold a lock that the future's destructor takes again. (Zed did not quit:
//! dropping a `watch::Sender` woke a task that held the matching receiver.)
//! The program is ending; its allocator returns the leaked memory.

use std::collections::VecDeque;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::thread::{self, ThreadId};

use parking_lot::Mutex;

/// What `push` did with an item.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Admission {
    /// Queued for the owner.
    Queued,
    /// The queue is closed; the item was leaked.
    Leaked,
}

struct State<T> {
    items: VecDeque<T>,
    closed: bool,
}

pub(crate) struct MainQueue<T> {
    owner: ThreadId,
    state: Mutex<State<T>>,
    refused: AtomicUsize,
}

impl<T> MainQueue<T> {
    /// The calling thread becomes the owner: the only thread that runs or
    /// drops queued items.
    pub(crate) fn new() -> Self {
        Self {
            owner: thread::current().id(),
            state: Mutex::new(State {
                items: VecDeque::new(),
                closed: false,
            }),
            refused: AtomicUsize::new(0),
        }
    }

    pub(crate) fn is_owner(&self) -> bool {
        thread::current().id() == self.owner
    }

    pub(crate) fn push(&self, item: T) -> Admission {
        let mut state = self.state.lock();
        if !state.closed {
            state.items.push_back(item);
            return Admission::Queued;
        }
        drop(state);
        self.refused.fetch_add(1, Ordering::Relaxed);
        std::mem::forget(item);
        Admission::Leaked
    }

    /// The next item, popped under the lock and returned without it so the
    /// caller can run it while others push.
    pub(crate) fn pop(&self) -> Option<T> {
        self.state.lock().items.pop_front()
    }

    /// Stop admission. Returns the items still queued (to be dropped by the
    /// owner, outside the lock), or None if the queue was already closed or
    /// the caller is not the owner, in which case nothing is taken.
    pub(crate) fn close(&self) -> Option<VecDeque<T>> {
        if !self.is_owner() {
            return None;
        }
        let mut state = self.state.lock();
        if state.closed {
            return None;
        }
        state.closed = true;
        Some(std::mem::take(&mut state.items))
    }

    pub(crate) fn is_closed(&self) -> bool {
        self.state.lock().closed
    }

    /// Items pushed after `close`.
    pub(crate) fn refused(&self) -> usize {
        self.refused.load(Ordering::Relaxed)
    }
}

impl<T> Drop for MainQueue<T> {
    fn drop(&mut self) {
        // The last handle may go away on any thread. Items still queued here
        // were never closed out by the owner; only the owner may drop them.
        if !self.is_owner() {
            let items = std::mem::take(&mut self.state.get_mut().items);
            std::mem::forget(items);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui::{ForegroundExecutor, PlatformDispatcher, Priority, RunnableVariant};
    use std::sync::Arc;
    use std::sync::atomic::AtomicBool;
    use std::time::Duration;

    struct Counted(Arc<AtomicUsize>);
    impl Drop for Counted {
        fn drop(&mut self) {
            self.0.fetch_add(1, Ordering::SeqCst);
        }
    }

    #[test]
    fn closed_queue_leaks_on_every_thread() {
        let drops = Arc::new(AtomicUsize::new(0));
        let queue = Arc::new(MainQueue::new());
        assert_eq!(queue.push(Counted(drops.clone())), Admission::Queued);
        let leftovers = queue.close().expect("owner closes once");
        assert_eq!(leftovers.len(), 1);
        drop(leftovers);
        assert_eq!(drops.load(Ordering::SeqCst), 1);
        assert!(queue.close().is_none());

        assert_eq!(queue.push(Counted(drops.clone())), Admission::Leaked);
        assert_eq!(drops.load(Ordering::SeqCst), 1);

        let other = queue.clone();
        let other_drops = drops.clone();
        let admission = thread::spawn(move || other.push(Counted(other_drops)))
            .join()
            .expect("push from another thread");
        assert_eq!(admission, Admission::Leaked);
        assert_eq!(drops.load(Ordering::SeqCst), 1);
        assert_eq!(queue.refused(), 2);
        assert!(queue.pop().is_none());
    }

    #[test]
    fn only_the_owner_closes() {
        let queue = Arc::new(MainQueue::<u8>::new());
        let other = queue.clone();
        assert!(
            thread::spawn(move || other.close().is_none())
                .join()
                .unwrap()
        );
        assert!(!queue.is_closed());
        assert!(queue.close().is_some());
    }

    #[test]
    fn last_handle_dropped_elsewhere_does_not_drop_items() {
        let drops = Arc::new(AtomicUsize::new(0));
        let queue = Arc::new(MainQueue::new());
        queue.push(Counted(drops.clone()));
        let other = queue.clone();
        drop(queue);
        thread::spawn(move || drop(other)).join().unwrap();
        assert_eq!(drops.load(Ordering::SeqCst), 0);
    }

    /// The dispatcher shape that matters: a foreground executor whose main
    /// queue is this type.
    struct MainOnly {
        queue: MainQueue<RunnableVariant>,
        background_used: AtomicBool,
    }

    impl PlatformDispatcher for MainOnly {
        fn is_main_thread(&self) -> bool {
            self.queue.is_owner()
        }
        fn dispatch(&self, runnable: RunnableVariant, _priority: Priority) {
            self.background_used.store(true, Ordering::SeqCst);
            drop(runnable);
        }
        fn dispatch_on_main_thread(&self, runnable: RunnableVariant, _priority: Priority) {
            self.queue.push(runnable);
        }
        fn dispatch_after(&self, _duration: Duration, runnable: RunnableVariant) {
            self.background_used.store(true, Ordering::SeqCst);
            drop(runnable);
        }
        fn spawn_realtime(&self, _f: Box<dyn FnOnce() + Send>) {
            unreachable!("not used by these tests");
        }
    }

    fn pump(dispatcher: &MainOnly) {
        while let Some(runnable) = dispatcher.queue.pop() {
            runnable.run();
        }
    }

    /// Zed's quit panic: a foreground task's handle (held by a value that a
    /// background thread released after the run loop stopped) was dropped on
    /// that thread; the cancellation scheduled the runnable there and the
    /// queue dropped it, destroying the local future on the wrong thread.
    #[test]
    fn local_task_canceled_from_another_thread_after_close_does_not_panic() {
        let dispatcher = Arc::new(MainOnly {
            queue: MainQueue::new(),
            background_used: AtomicBool::new(false),
        });
        let foreground = ForegroundExecutor::new(dispatcher.clone());
        let (_sender, receiver) = futures::channel::oneshot::channel::<()>();
        let task = foreground.spawn(async move {
            let _ = receiver.await;
        });
        pump(&dispatcher);
        drop(dispatcher.queue.close().expect("owner closes"));

        thread::spawn(move || drop(task))
            .join()
            .expect("dropping the handle off the main thread must not panic");
        assert_eq!(dispatcher.queue.refused(), 1);
        assert!(!dispatcher.background_used.load(Ordering::SeqCst));
    }

    /// Zed's quit deadlock: the application's destruction wakes a foreground
    /// task under a lock, and the task's future takes that lock when dropped.
    #[test]
    fn wake_under_a_lock_on_the_owner_after_close_does_not_destroy_the_future() {
        struct TakesLock(Arc<Mutex<()>>, Arc<AtomicBool>);
        impl Drop for TakesLock {
            fn drop(&mut self) {
                self.1.store(self.0.try_lock().is_none(), Ordering::SeqCst);
            }
        }
        let dispatcher = Arc::new(MainOnly {
            queue: MainQueue::new(),
            background_used: AtomicBool::new(false),
        });
        let foreground = ForegroundExecutor::new(dispatcher.clone());
        let lock = Arc::new(Mutex::new(()));
        let would_deadlock = Arc::new(AtomicBool::new(false));
        let held = TakesLock(lock.clone(), would_deadlock.clone());
        let (sender, receiver) = futures::channel::oneshot::channel::<()>();
        foreground
            .spawn(async move {
                let _held = held;
                let _ = receiver.await;
            })
            .detach();
        pump(&dispatcher);
        drop(dispatcher.queue.close().expect("owner closes"));
        let guard = lock.lock();
        drop(sender);
        drop(guard);
        assert!(!would_deadlock.load(Ordering::SeqCst));
        assert_eq!(dispatcher.queue.refused(), 1);
    }
}
