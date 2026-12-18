//! Account for live material payloads across managers, clients and render
//! targets. Reservations outlive the Wayland handles when retained by a
//! pending commit, a current surface, an element or a target cache.
use std::sync::{
    atomic::{AtomicUsize, Ordering::Relaxed},
    Arc,
};

#[derive(Debug)]
pub struct Pool {
    used: AtomicUsize,
    limit: usize,
}

impl Pool {
    pub fn new(limit: usize) -> Self {
        Self {
            used: AtomicUsize::new(0),
            limit,
        }
    }

    fn claim(&self, n: usize) -> bool {
        // This controls capacity only. Arc, the display thread and the
        // renderer own publication of the payload, never these counters.
        self.used
            .try_update(Relaxed, Relaxed, |v| {
                v.checked_add(n).filter(|&total| total <= self.limit)
            })
            .is_ok()
    }
}

#[derive(Debug)]
pub struct Account {
    shared: Arc<Pool>,
    client: Pool,
    pub work: u64,
}

impl Account {
    pub fn new(shared: Arc<Pool>, client: usize, work: u64) -> Arc<Self> {
        Arc::new(Self {
            shared,
            client: Pool::new(client),
            work,
        })
    }

    pub fn reserve(self: &Arc<Self>, bytes: usize) -> Option<Lease> {
        let mut lease = Lease {
            owner: self.clone(),
            bytes: 0,
        };
        lease.resize(bytes).then_some(lease)
    }
}

#[derive(Debug)]
pub struct Lease {
    owner: Arc<Account>,
    bytes: usize,
}

impl Lease {
    pub fn owner(&self) -> &Arc<Account> {
        &self.owner
    }

    pub fn resize(&mut self, bytes: usize) -> bool {
        if bytes > self.bytes {
            let n = bytes - self.bytes;
            if !self.owner.client.claim(n) {
                return false;
            }
            if !self.owner.shared.claim(n) {
                self.owner.client.used.fetch_sub(n, Relaxed);
                return false;
            }
        } else if bytes < self.bytes {
            let n = self.bytes - bytes;
            self.owner.shared.used.fetch_sub(n, Relaxed);
            self.owner.client.used.fetch_sub(n, Relaxed);
        }
        self.bytes = bytes;
        true
    }
}

impl Drop for Lease {
    fn drop(&mut self) {
        self.resize(0);
    }
}

#[test]
fn accounting_survives_rejection_and_release() {
    let p = Arc::new(Pool::new(100));
    let a = Account::new(p.clone(), 80, 10);
    let b = Account::new(p.clone(), 80, 10);
    let mut first = a.reserve(60).unwrap();
    let second = b.reserve(40).unwrap();
    assert!(!first.resize(65));
    assert!(!first.resize(usize::MAX));
    drop(second);
    assert!(!first.resize(81));
    assert!(first.resize(80));
    assert!(first.resize(20));
    assert!(b.reserve(80).is_some());
    drop(first);
    assert_eq!(p.used.load(Relaxed), 0);
    assert_eq!(a.client.used.load(Relaxed), 0);
}
