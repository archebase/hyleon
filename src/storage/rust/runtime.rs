use std::future::Future;
use std::io;
use std::sync::OnceLock;

use tokio::runtime::{Builder, Handle, Runtime};

const MAX_WORKER_THREADS: usize = 8;

static RUNTIME: OnceLock<Runtime> = OnceLock::new();

pub fn runtime() -> Result<&'static Runtime, io::Error> {
    get_or_init(&RUNTIME, build_runtime)
}

pub fn handle() -> Result<Handle, io::Error> {
    Ok(runtime()?.handle().clone())
}

pub fn block_on<F: Future>(future: F) -> Result<F::Output, io::Error> {
    Ok(runtime()?.block_on(future))
}

fn build_runtime() -> io::Result<Runtime> {
    Builder::new_multi_thread()
        .worker_threads(worker_threads())
        .enable_all()
        .build()
}

fn worker_threads() -> usize {
    std::thread::available_parallelism()
        .map_or(1, |parallelism| parallelism.get().min(MAX_WORKER_THREADS))
}

fn get_or_init<T: Send + Sync + 'static>(
    slot: &OnceLock<T>,
    init: impl FnOnce() -> io::Result<T>,
) -> Result<&T, io::Error> {
    if let Some(value) = slot.get() {
        Ok(value)
    } else {
        let built = init()?;
        Ok(slot.get_or_init(|| built))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicUsize, Ordering};

    #[test]
    fn a_failed_initialization_is_retried_and_only_a_success_is_cached() {
        let slot: OnceLock<u32> = OnceLock::new();
        let attempts = AtomicUsize::new(0);

        let first = get_or_init(&slot, || {
            attempts.fetch_add(1, Ordering::SeqCst);
            Err(io::Error::other("no threads available"))
        });
        assert!(first.is_err());
        assert_eq!(attempts.load(Ordering::SeqCst), 1);
        assert!(slot.get().is_none(), "the failed build was cached");

        let second = get_or_init(&slot, || {
            attempts.fetch_add(1, Ordering::SeqCst);
            Ok(7u32)
        });
        assert_eq!(second.copied().unwrap(), 7);
        assert_eq!(attempts.load(Ordering::SeqCst), 2);

        let third = get_or_init(&slot, || {
            attempts.fetch_add(1, Ordering::SeqCst);
            Ok(9u32)
        });
        assert_eq!(third.copied().unwrap(), 7);
        assert_eq!(
            attempts.load(Ordering::SeqCst),
            2,
            "a cached runtime was built again"
        );
    }

    #[test]
    fn the_runtime_caps_its_worker_threads() {
        let parallelism = std::thread::available_parallelism().map_or(1, std::num::NonZero::get);
        assert_eq!(worker_threads(), parallelism.min(MAX_WORKER_THREADS));
        assert_eq!(runtime().unwrap().metrics().num_workers(), worker_threads());
    }
}
