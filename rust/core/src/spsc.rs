// SPDX-License-Identifier: MIT
//! Single producer, single consumer queue of datagrams, without lock: the
//! network thread hands the received packets to the audio thread, which hands
//! back the packets to send. Fixed slots, no allocation.
//!
//! `split()` gives the two ends; each one is used by one thread only.

use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicU32, Ordering};

pub const SLOTS: u32 = 256; // power of two
pub const MTU: usize = 1500;

#[derive(Clone)]
pub struct Slot {
    pub len: u16,
    pub stream: u16,
    pub data: [u8; MTU],
}

impl Slot {
    pub const EMPTY: Slot = Slot { len: 0, stream: 0, data: [0; MTU] };

    pub fn bytes(&self) -> &[u8] {
        &self.data[..usize::from(self.len)]
    }
}

pub struct Spsc {
    head: AtomicU32, // written by the producer
    tail: AtomicU32, // written by the consumer
    slot: [UnsafeCell<Slot>; SLOTS as usize],
}

// The producer only touches the slots between tail and head it reserved, the
// consumer only the published ones: never the same slot at the same time.
unsafe impl Sync for Spsc {}

pub struct Producer<'a>(&'a Spsc);
pub struct Consumer<'a>(&'a Spsc);

impl Spsc {
    pub const fn new() -> Self {
        Spsc {
            head: AtomicU32::new(0),
            tail: AtomicU32::new(0),
            slot: [const { UnsafeCell::new(Slot::EMPTY) }; SLOTS as usize],
        }
    }

    /// The two ends of the queue
    pub fn split(&mut self) -> (Producer<'_>, Consumer<'_>) {
        (Producer(self), Consumer(self))
    }
}

impl Default for Spsc {
    fn default() -> Self {
        Self::new()
    }
}

impl Producer<'_> {
    /// Free slot to fill, or None when the queue is full
    pub fn reserve(&mut self) -> Option<&mut Slot> {
        let q = self.0;
        let head = q.head.load(Ordering::Relaxed);
        let tail = q.tail.load(Ordering::Acquire);
        if head.wrapping_sub(tail) < SLOTS {
            // SAFETY: the consumer does not read this slot before commit()
            Some(unsafe { &mut *q.slot[(head & (SLOTS - 1)) as usize].get() })
        } else {
            None
        }
    }

    /// Publish the slot given by reserve()
    pub fn commit(&mut self) {
        let q = self.0;
        let head = q.head.load(Ordering::Relaxed);
        q.head.store(head.wrapping_add(1), Ordering::Release);
    }
}

impl Consumer<'_> {
    /// Oldest slot, or None when the queue is empty
    pub fn peek(&mut self) -> Option<&Slot> {
        let q = self.0;
        let tail = q.tail.load(Ordering::Relaxed);
        let head = q.head.load(Ordering::Acquire);
        if head != tail {
            // SAFETY: published, the producer does not write it before release()
            Some(unsafe { &*q.slot[(tail & (SLOTS - 1)) as usize].get() })
        } else {
            None
        }
    }

    /// Number of published slots
    pub fn available(&self) -> u32 {
        let q = self.0;
        let tail = q.tail.load(Ordering::Relaxed);
        q.head.load(Ordering::Acquire).wrapping_sub(tail)
    }

    /// Published slot k, k < available()
    pub fn at(&self, k: u32) -> &Slot {
        let q = self.0;
        let tail = q.tail.load(Ordering::Relaxed);
        // SAFETY: published, the producer does not write it before release_n()
        unsafe { &*q.slot[(tail.wrapping_add(k) & (SLOTS - 1)) as usize].get() }
    }

    /// Give back the n oldest slots
    pub fn release_n(&mut self, n: u32) {
        let q = self.0;
        let tail = q.tail.load(Ordering::Relaxed);
        q.tail.store(tail.wrapping_add(n), Ordering::Release);
    }

    /// Give back the slot given by peek()
    pub fn release(&mut self) {
        let q = self.0;
        let tail = q.tail.load(Ordering::Relaxed);
        q.tail.store(tail.wrapping_add(1), Ordering::Release);
    }
}

// Each end moves to its thread
unsafe impl Send for Producer<'_> {}
unsafe impl Send for Consumer<'_> {}
