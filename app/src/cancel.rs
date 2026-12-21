//! A flag that stops work from another thread.

use crate::platform::Job;
use std::sync::atomic::{AtomicBool, Ordering::SeqCst};
use std::sync::Arc;
use std::time::Duration;

#[derive(Clone, Default)]
pub struct Cancel(Arc<AtomicBool>);

impl Cancel {
    pub fn set(&self) {
        self.0.store(true, SeqCst);
    }

    pub fn is_set(&self) -> bool {
        self.0.load(SeqCst)
    }

    /// Ends every process in `job` when this is set. Stops watching when dropped.
    pub fn end_job(&self, job: &Arc<Job>) -> Watch {
        let done = Cancel::default();
        let (cancel, finished, job) = (self.clone(), done.clone(), job.clone());
        std::thread::spawn(move || {
            while !finished.is_set() {
                if cancel.is_set() {
                    return job.terminate();
                }
                std::thread::sleep(Duration::from_millis(50));
            }
        });
        Watch(done)
    }
}

pub struct Watch(Cancel);

impl Drop for Watch {
    fn drop(&mut self) {
        self.0.set();
    }
}
