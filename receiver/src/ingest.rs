// SPDX-License-Identifier: Apache-2.0
//! Reusable v1 batch ingestion, contiguous prefix tracking, loss accounting, and
//! binary `MMRC` receipt generation.
//!
//! Designed so both the `micro` receiver plugin and application-specific ingest
//! plugins (e.g. during a staged v0 -> v1 migration) share one exact protocol
//! state machine without duplicating contiguous-prefix or eviction rules.

use crate::protocol::{Batch, Loss, Receipt, Role, Stream};
use crate::{Error, Kind, RECORD_HEADER_LEN};

/// Disjoint, sorted, inclusive sequence intervals accounting for received
/// originals and explicit eviction loss declarations.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct PrefixState {
    ranges: Vec<(u64, u64)>,
}

impl PrefixState {
    pub fn new() -> Self {
        Self { ranges: Vec::new() }
    }

    /// Initialize a stream baseline from an existing external cursor `floor`,
    /// accounting for `1..=floor` so the next record `floor + 1` advances the
    /// durable prefix without a re-upload storm or an unaccounted gap.
    pub fn from_seeded_floor(floor: u64) -> Self {
        let mut state = Self::new();
        if floor > 0 {
            state.account(1, floor);
        }
        state
    }

    pub fn from_ranges(ranges: impl IntoIterator<Item = (u64, u64)>) -> Self {
        let mut state = Self::new();
        for (lo, hi) in ranges {
            if lo > 0 && hi >= lo {
                state.account(lo, hi);
            }
        }
        state
    }

    pub fn ranges(&self) -> &[(u64, u64)] {
        &self.ranges
    }

    /// Account for inclusive sequence interval `[lo, hi]`, merging any
    /// adjacent or overlapping intervals.
    pub fn account(&mut self, lo: u64, hi: u64) {
        if lo == 0 || hi < lo {
            return;
        }
        let mut merged_lo = lo;
        let mut merged_hi = hi;
        let mut out = Vec::with_capacity(self.ranges.len() + 1);
        let mut inserted = false;
        for &(r_lo, r_hi) in &self.ranges {
            if r_hi < merged_lo.saturating_sub(1) {
                out.push((r_lo, r_hi));
            } else if r_lo > merged_hi.saturating_add(1) {
                if !inserted {
                    out.push((merged_lo, merged_hi));
                    inserted = true;
                }
                out.push((r_lo, r_hi));
            } else {
                merged_lo = merged_lo.min(r_lo);
                merged_hi = merged_hi.max(r_hi);
            }
        }
        if !inserted {
            out.push((merged_lo, merged_hi));
        }
        self.ranges = out;
    }

    /// Highest contiguous sequence accounted for starting at 1 (0 if seq 1 is absent).
    pub fn through(&self) -> u64 {
        match self.ranges.first() {
            Some(&(1, hi)) => hi,
            _ => 0,
        }
    }
}

/// Result of checking a stored record at `seq` against incoming original bytes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StoredRecord {
    /// No record is currently stored at `seq`.
    Absent,
    /// Stored bytes match incoming original bytes identically (idempotent resend).
    Identical,
    /// Stored bytes differ from incoming original bytes (identity conflict).
    Conflict,
}

/// Outcome of evaluating one v1 batch against `destination` and `PrefixState`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum IngestOutcome {
    /// Batch is valid and conflict-free. `new_sequences` lists sequences not
    /// previously stored; `evicted_ranges` lists newly decoded `Loss::Evicted`
    /// spans; `receipt` is the encoded binary `MMRC` destination receipt for
    /// `through`.
    Accepted {
        new_sequences: Vec<u64>,
        evicted_ranges: Vec<(u64, u64)>,
        through: u64,
        receipt: Vec<u8>,
    },
    /// Batch destination did not match this receiver's destination ID.
    WrongDestination { expected: u64, got: u64 },
    /// An incoming record at `seq` conflicted with previously stored bytes.
    Conflict { seq: u64 },
}

/// Verify that `caller` is the immediate authenticated sender of `batch`:
/// either the direct origin (no hops) or the final hop (relayed, `origin != caller`).
pub fn sender_matches_batch(batch: &Batch<'_>, caller: u64) -> bool {
    match batch.hops.last() {
        None => batch.stream.origin == caller,
        Some(hop) => hop.node == caller && batch.stream.origin != caller,
    }
}

/// Encode a binary v1 `MMRC` destination receipt.
pub fn encode_destination_receipt(
    stream: Stream<'_>,
    destination: u64,
    through: u64,
) -> Result<Vec<u8>, Error> {
    let mut out = Vec::new();
    Receipt {
        stream,
        role: Role::Destination,
        issuer: destination,
        destination,
        through,
    }
    .encode(&mut out)?;
    Ok(out)
}

/// Decode and evaluate one v1 batch against `destination`, `state`, and a
/// storage lookup closure `check_stored(seq, original_record_bytes)`.
///
/// `state` is only mutated after all records in the batch pass conflict checks,
/// so callers can abort before committing on `IngestOutcome::Conflict`.
pub fn evaluate_v1_batch<'a, F>(
    body: &'a [u8],
    destination: u64,
    state: &mut PrefixState,
    mut check_stored: F,
) -> Result<(Batch<'a>, IngestOutcome), Error>
where
    F: FnMut(u64, &'a [u8]) -> StoredRecord,
{
    let batch = Batch::decode(body)?;
    if batch.destination != destination {
        let got = batch.destination;
        return Ok((
            batch,
            IngestOutcome::WrongDestination {
                expected: destination,
                got,
            },
        ));
    }

    let records_size: usize = batch
        .records
        .iter()
        .map(|r| RECORD_HEADER_LEN + r.payload.len())
        .sum();
    let mut originals = &body[body.len() - records_size..];

    let mut new_sequences = Vec::new();
    let mut evicted_ranges = Vec::new();
    for record in &batch.records {
        let (original, rest) = originals.split_at(RECORD_HEADER_LEN + record.payload.len());
        originals = rest;
        match check_stored(record.seq, original) {
            StoredRecord::Conflict => {
                let seq = record.seq;
                return Ok((batch, IngestOutcome::Conflict { seq }));
            }
            StoredRecord::Identical => {}
            StoredRecord::Absent => {
                new_sequences.push(record.seq);
                if record.kind == Kind::Loss
                    && let Loss::Evicted { first, last } = Loss::decode(record.seq, record.payload)?
                {
                    evicted_ranges.push((first, last));
                }
            }
        }
    }

    // All records validated and conflict-free: advance prefix state.
    for &(first, last) in &evicted_ranges {
        state.account(first, last);
    }
    if let (Some(first), Some(last)) = (batch.records.first(), batch.records.last()) {
        state.account(first.seq, last.seq);
    }
    let through = state.through();
    let receipt = encode_destination_receipt(batch.stream, destination, through)?;
    Ok((
        batch,
        IngestOutcome::Accepted {
            new_sequences,
            evicted_ranges,
            through,
            receipt,
        },
    ))
}
