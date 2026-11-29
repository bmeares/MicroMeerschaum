// SPDX-License-Identifier: Apache-2.0
use std::collections::BTreeMap;

use micromeerschaum::{
    Hop, Kind, Record, Transport,
    ingest::{IngestOutcome, PrefixState, StoredRecord, evaluate_v1_batch, sender_matches_batch},
    protocol::{Batch, Loss, Receipt, Role, Stream},
};

fn build_v1_batch(
    origin: u64,
    generation: u64,
    destination: u64,
    key: &str,
    hops: Vec<Hop>,
    records: Vec<Record<'_>>,
) -> Vec<u8> {
    let mut out = Vec::new();
    Batch {
        stream: Stream {
            origin,
            generation,
            key,
        },
        destination,
        hops,
        records,
    }
    .encode(&mut out)
    .expect("encode v1 batch");
    out
}

#[test]
fn seeded_floor_advances_without_gap_or_reupload() {
    let mut state = PrefixState::from_seeded_floor(500);
    assert_eq!(state.through(), 500);

    let key = "walter\x1fradar\x1fld2450";
    let dest = 5460545u64;
    let origin = 0x206ef1dcca28u64;

    // Empty probe batch returns seeded floor 500.
    let probe = build_v1_batch(origin, 1, dest, key, vec![], vec![]);
    let mut stored: BTreeMap<u64, Vec<u8>> = BTreeMap::new();
    let (batch, outcome) = evaluate_v1_batch(&probe, dest, &mut state, |seq, bytes| {
        match stored.get(&seq) {
            None => StoredRecord::Absent,
            Some(old) if old.as_slice() == bytes => StoredRecord::Identical,
            Some(_) => StoredRecord::Conflict,
        }
    })
    .unwrap();
    assert!(sender_matches_batch(&batch, origin));
    let IngestOutcome::Accepted {
        through, receipt, ..
    } = outcome
    else {
        panic!("expected accepted");
    };
    assert_eq!(through, 500);
    let rcpt = Receipt::decode(&receipt).unwrap();
    assert_eq!(rcpt.role, Role::Destination);
    assert_eq!(rcpt.through, 500);

    // Next batch starting at 501 advances prefix cleanly to 502.
    let rec1 = Record {
        kind: Kind::Data,
        seq: 501,
        mono_us: 1000,
        boot: 2,
        payload: b"ping1",
    };
    let rec2 = Record {
        kind: Kind::Data,
        seq: 502,
        mono_us: 2000,
        boot: 2,
        payload: b"ping2",
    };
    let body = build_v1_batch(origin, 1, dest, key, vec![], vec![rec1, rec2]);
    let (_, outcome) = evaluate_v1_batch(&body, dest, &mut state, |seq, bytes| {
        match stored.get(&seq) {
            None => {
                stored.insert(seq, bytes.to_vec());
                StoredRecord::Absent
            }
            Some(old) if old.as_slice() == bytes => StoredRecord::Identical,
            Some(_) => StoredRecord::Conflict,
        }
    })
    .unwrap();
    let IngestOutcome::Accepted {
        new_sequences,
        through,
        ..
    } = outcome
    else {
        panic!("expected accepted");
    };
    assert_eq!(new_sequences, vec![501, 502]);
    assert_eq!(through, 502);

    // Identical resend is idempotent; conflicting payload at 501 returns Conflict.
    let (_, resend) = evaluate_v1_batch(&body, dest, &mut state, |seq, bytes| {
        match stored.get(&seq) {
            None => StoredRecord::Absent,
            Some(old) if old.as_slice() == bytes => StoredRecord::Identical,
            Some(_) => StoredRecord::Conflict,
        }
    })
    .unwrap();
    assert!(matches!(
        resend,
        IngestOutcome::Accepted {
            new_sequences,
            through: 502,
            ..
        } if new_sequences.is_empty()
    ));

    let bad = build_v1_batch(
        origin,
        1,
        dest,
        key,
        vec![],
        vec![Record {
            kind: Kind::Data,
            seq: 501,
            mono_us: 1000,
            boot: 2,
            payload: b"DIFF!",
        }],
    );
    let (_, conflict) = evaluate_v1_batch(&bad, dest, &mut state, |seq, bytes| {
        match stored.get(&seq) {
            None => StoredRecord::Absent,
            Some(old) if old.as_slice() == bytes => StoredRecord::Identical,
            Some(_) => StoredRecord::Conflict,
        }
    })
    .unwrap();
    assert_eq!(conflict, IngestOutcome::Conflict { seq: 501 });
}

#[test]
fn eviction_loss_advances_prefix_across_gap_and_validates_relay_hop() {
    let mut state = PrefixState::from_seeded_floor(10);
    let key = "walter\x1fradar\x1fld2450";
    let dest = 5460545u64;
    let origin = 100u64;
    let relay = 200u64;

    // Sequence 11..15 lost; seq 16 is data, seq 17 is eviction declaration for 11..15.
    let loss_bytes = Loss::Evicted {
        first: 11,
        last: 15,
    }
    .encode(17)
    .unwrap();
    let batch_bytes = build_v1_batch(
        origin,
        1,
        dest,
        key,
        vec![Hop {
            node: relay,
            received_us: 1_732_900_000_000_000,
            transport: Transport::Ble,
        }],
        vec![
            Record {
                kind: Kind::Data,
                seq: 16,
                mono_us: 5000,
                boot: 3,
                payload: b"after-gap",
            },
            Record {
                kind: Kind::Loss,
                seq: 17,
                mono_us: 5001,
                boot: 3,
                payload: &loss_bytes,
            },
        ],
    );
    let (batch, outcome) =
        evaluate_v1_batch(&batch_bytes, dest, &mut state, |_, _| StoredRecord::Absent).unwrap();
    assert!(sender_matches_batch(&batch, relay));
    assert!(!sender_matches_batch(&batch, origin));
    let IngestOutcome::Accepted {
        evicted_ranges,
        through,
        ..
    } = outcome
    else {
        panic!("expected accepted");
    };
    assert_eq!(evicted_ranges, vec![(11, 15)]);
    assert_eq!(through, 17);
}
