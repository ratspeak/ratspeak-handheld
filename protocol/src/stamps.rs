//! One explicitly owned, fallibly allocated proof-of-work job per firmware owner.
use super::*;
use lxmf_lite_core::stamp::{Progress, StampKind, StampSearch};
use rns_lite_core::stamps::{NetworkStampSearch, Progress as NetworkProgress};

pub struct RsHandheldStamp {
    search: StampSearch,
}
const _: () = assert!(core::mem::size_of::<RsHandheldStamp>() <= 384);

/// Highest stamp cost a job accepts, 20.0 in 8.8 fixed point.
pub const RS_HANDHELD_STAMP_COST_MAX_FP: u16 = 20 * 256;

#[repr(C)]
pub struct RsHandheldStampProgress {
    pub attempts: u64,
    pub stamp: [u8; 32],
    pub completed_rounds: u16,
    pub total_rounds: u16,
    /// Stamp value in 8.8 fixed point, saturated at `u16::MAX`.
    pub value_fp: u16,
    /// 0 preparing, 1 searching, 2 complete, 3 exhausted, 4 cancelled.
    pub state: u8,
}

pub struct RsHandheldNetworkStamp {
    search: NetworkSearch,
}

enum NetworkSearch {
    Destination {
        search: NetworkStampSearch,
        nonce: [u8; 14],
    },
    Link(rns_link::LinkRequestKeySearch),
}

/// Start a detached destination stamp (kind 0, 90 bytes of public material)
/// or a Link key search (kind 1, 16-byte destination in the material buffer).
/// The seed is an initial nonce for kind 0 and an Ed25519 private seed for kind 1.
/// # Safety
/// `material` and `seed` are readable for the declared sizes; `out` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_network_stamp_create(
    kind: u8,
    material: *const [u8; 90],
    cost_fp: u16,
    seed: *const [u8; 32],
    out: *mut *mut RsHandheldNetworkStamp,
) -> RsHandheldStatus {
    guard(|| {
        if material.is_null() || seed.is_null() || out.is_null() || kind > 1 {
            return RsHandheldStatus::ErrInvalidArg;
        }
        let material = unsafe { &*material };
        let seed = unsafe { &*seed };
        let search = if kind == 0 {
            let Ok(search) = NetworkStampSearch::new(material, cost_fp, u64::MAX) else {
                return RsHandheldStatus::ErrUnsupported;
            };
            NetworkSearch::Destination {
                search,
                nonce: seed[..14].try_into().unwrap(),
            }
        } else {
            let destination = material[..16].try_into().unwrap();
            let Ok(search) = rns_link::LinkRequestKeySearch::new(destination, seed, cost_fp) else {
                return RsHandheldStatus::ErrUnsupported;
            };
            NetworkSearch::Link(search)
        };
        let raw =
            unsafe { alloc::alloc::alloc(core::alloc::Layout::new::<RsHandheldNetworkStamp>()) }
                .cast::<RsHandheldNetworkStamp>();
        if raw.is_null() {
            return RsHandheldStatus::ErrCapacity;
        }
        unsafe {
            raw.write(RsHandheldNetworkStamp { search });
            *out = raw;
        }
        RsHandheldStatus::Ok
    })
}

/// Step a network search. For a completed Link job, `stamp` holds the ephemeral
/// X25519 private key. Keep it confidential and wipe it after use.
/// # Safety
/// Exclusive live `job`, valid `out`, and a CSPRNG callback that fills its buffer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_network_stamp_step(
    job: *mut RsHandheldNetworkStamp,
    attempts: u32,
    fill: Option<unsafe extern "C" fn(*mut u8, usize)>,
    out: *mut RsHandheldStampProgress,
) -> RsHandheldStatus {
    guard(|| {
        if job.is_null() || out.is_null() || attempts > 1024 {
            return RsHandheldStatus::ErrInvalidArg;
        }
        let mut result = RsHandheldStampProgress {
            attempts: 0,
            stamp: [0; 32],
            completed_rounds: 0,
            total_rounds: 0,
            value_fp: 0,
            state: 1,
        };
        let mut complete = |value_fp: u32, stamp: &[u8]| {
            result.state = 2;
            result.value_fp = u16::try_from(value_fp).unwrap_or(u16::MAX);
            result.stamp[..stamp.len()].copy_from_slice(stamp);
        };
        match &mut unsafe { &mut *job }.search {
            NetworkSearch::Destination { search, nonce } => {
                let progress = search.step(attempts, |candidate| {
                    *candidate = *nonce;
                    let next = u64::from_le_bytes(nonce[..8].try_into().unwrap()).wrapping_add(1);
                    nonce[..8].copy_from_slice(&next.to_le_bytes());
                });
                if let NetworkProgress::Complete { value_fp, stamp } = progress {
                    complete(value_fp, &stamp);
                }
                result.attempts = search.attempts();
            }
            NetworkSearch::Link(search) => {
                let Some(fill) = fill else {
                    return RsHandheldStatus::ErrInvalidArg;
                };
                let progress = search.step(attempts, |candidate| unsafe {
                    fill(candidate.as_mut_ptr(), candidate.len());
                });
                if let NetworkProgress::Complete { value_fp, .. } = progress {
                    complete(
                        value_fp,
                        search.x25519_private_key().expect("completed search"),
                    );
                }
                result.attempts = search.attempts();
            }
        }
        unsafe { *out = result };
        RsHandheldStatus::Ok
    })
}

/// # Safety
/// A non-null job was allocated by `rs_handheld_network_stamp_create` and is exclusively owned.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_network_stamp_destroy(job: *mut RsHandheldNetworkStamp) {
    if !job.is_null() {
        unsafe {
            drop(Box::from_raw(job));
        }
    }
}

/// Start a bounded job (kind 0 recipient, 1 propagation) for `cost_fp`, a cost in 8.8 fixed
/// point (256 per unit, at most 20.0). The runtime owns at
/// most one, additionally limits elapsed time, and destroys it on every exit.
/// No ephemeral encryption key or plaintext is retained in this job.
///
/// # Safety
/// `material`/`seed` read 32 bytes; `out` writes a new owned pointer. Regions
/// must be non-null and disjoint. Seed is fresh CSPRNG entropy. Destroy exactly
/// once; serialize all job calls. Refusal leaves `out` unchanged.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_stamp_create(
    material: *const [u8; 32],
    kind: u8,
    cost_fp: u16,
    seed: *const [u8; 32],
    attempt_limit: u64,
    out: *mut *mut RsHandheldStamp,
) -> RsHandheldStatus {
    guard(|| {
        if material.is_null()
            || seed.is_null()
            || out.is_null()
            || kind > 1
            || attempt_limit > 8_388_608
        {
            return RsHandheldStatus::ErrInvalidArg;
        }
        if cost_fp > RS_HANDHELD_STAMP_COST_MAX_FP {
            return RsHandheldStatus::ErrUnsupported;
        }
        let kind = if kind == 0 {
            StampKind::Message
        } else {
            StampKind::Propagation
        };
        // SAFETY: checked 32-byte inputs.
        let Ok(search) = StampSearch::new_fp(
            unsafe { *material },
            kind,
            cost_fp,
            unsafe { *seed },
            attempt_limit,
        ) else {
            return RsHandheldStatus::ErrUnsupported;
        };
        let layout = core::alloc::Layout::new::<RsHandheldStamp>();
        // SAFETY: nonzero layout; initialize before exposing the fallible allocation.
        let raw = unsafe { alloc::alloc::alloc(layout) } as *mut RsHandheldStamp;
        if raw.is_null() {
            return RsHandheldStatus::ErrInternal;
        }
        unsafe {
            raw.write(RsHandheldStamp { search });
            *out = raw;
        }
        RsHandheldStatus::Ok
    })
}

/// Run at most four preparation rounds or 1024 nonces per call. Firmware should
/// begin with one round / 16 nonces and use its own elapsed-time slice guard;
/// operation counts alone make no claim about ESP32 throughput.
///
/// # Safety
/// `job` is live, exclusively owned; `out` writes a disjoint aligned progress.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_stamp_step(
    job: *mut RsHandheldStamp,
    round_budget: u16,
    attempt_budget: u32,
    out: *mut RsHandheldStampProgress,
) -> RsHandheldStatus {
    guard(|| {
        if job.is_null() || out.is_null() || round_budget > 4 || attempt_budget > 1024 {
            return RsHandheldStatus::ErrInvalidArg;
        }
        // SAFETY: caller's live exclusive job and writable disjoint progress.
        let search = unsafe { &mut (*job).search };
        let progress = search.step(round_budget, attempt_budget);
        let mut result = RsHandheldStampProgress {
            attempts: search.attempts(),
            stamp: [0; 32],
            completed_rounds: 0,
            total_rounds: 0,
            value_fp: 0,
            state: 0,
        };
        match progress {
            Progress::Preparing { completed, total } => {
                result.completed_rounds = completed;
                result.total_rounds = total;
            }
            Progress::Searching { .. } => result.state = 1,
            Progress::Complete { stamp, value } => {
                result.state = 2;
                result.stamp = stamp;
                result.value_fp = u16::try_from(value).unwrap_or(u16::MAX);
            }
            Progress::Exhausted => result.state = 3,
            Progress::Cancelled => result.state = 4,
        }
        unsafe {
            *out = result;
        }
        RsHandheldStatus::Ok
    })
}

/// Cancel an active job; terminal results are stable.
/// # Safety
/// `job` is live and exclusively owned.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_stamp_cancel(job: *mut RsHandheldStamp) -> RsHandheldStatus {
    guard(|| {
        if job.is_null() {
            return RsHandheldStatus::ErrInvalidArg;
        }
        unsafe {
            (*job).search.cancel();
        }
        RsHandheldStatus::Ok
    })
}

/// Release a job; null is a no-op.
/// # Safety
/// A non-null pointer was returned by create, remains live/exclusively owned,
/// and is destroyed exactly once. No other caller may retain or use it.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_stamp_destroy(job: *mut RsHandheldStamp) {
    if !job.is_null() {
        // SAFETY: exactly the allocation created above, under caller ownership.
        unsafe {
            drop(Box::from_raw(job));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn progress() -> RsHandheldStampProgress {
        RsHandheldStampProgress {
            attempts: 0,
            stamp: [0; 32],
            completed_rounds: 0,
            total_rounds: 0,
            value_fp: 0,
            state: 99,
        }
    }
    #[test]
    fn bounded_ffi_work_cancellation_and_free_cost() {
        unsafe {
            let mut job = core::ptr::null_mut();
            let mut out = progress();
            assert_eq!(
                rs_handheld_stamp_create(&[1; 32], 1, 20 * 256 + 1, &[2; 32], 10, &mut job),
                RsHandheldStatus::ErrUnsupported
            );
            assert!(job.is_null());
            assert_eq!(
                rs_handheld_stamp_create(&[1; 32], 1, 16 * 256, &[2; 32], 10, &mut job),
                RsHandheldStatus::Ok
            );
            assert_eq!(
                rs_handheld_stamp_step(job, 5, 0, &mut out),
                RsHandheldStatus::ErrInvalidArg
            );
            assert_eq!(out.state, 99);
            assert_eq!(
                rs_handheld_stamp_step(job, 1, 16, &mut out),
                RsHandheldStatus::Ok
            );
            assert_eq!(
                (
                    out.state,
                    out.completed_rounds,
                    out.total_rounds,
                    out.attempts
                ),
                (0, 1, 1000, 0)
            );
            rs_handheld_stamp_cancel(job);
            rs_handheld_stamp_step(job, 4, 1024, &mut out);
            assert_eq!(out.state, 4);
            rs_handheld_stamp_destroy(job);
            assert_eq!(
                rs_handheld_stamp_create(&[1; 32], 1, 0, &[2; 32], 0, &mut job),
                RsHandheldStatus::Ok
            );
            // No attempts allowed: exhausted at once, and the terminal state is stable.
            rs_handheld_stamp_step(job, 0, 0, &mut out);
            assert_eq!(out.state, 3);
            rs_handheld_stamp_cancel(job);
            rs_handheld_stamp_step(job, 0, 0, &mut out);
            assert_eq!(out.state, 3);
            rs_handheld_stamp_destroy(job);
            // Cost zero still prepares the workblock, then completes with the seed.
            assert_eq!(
                rs_handheld_stamp_create(&[1; 32], 1, 0, &[2; 32], 1, &mut job),
                RsHandheldStatus::Ok
            );
            for _ in 0..250 {
                rs_handheld_stamp_step(job, 4, 0, &mut out);
            }
            rs_handheld_stamp_step(job, 0, 1, &mut out);
            assert_eq!((out.state, out.stamp), (2, [2; 32]));
            rs_handheld_stamp_cancel(job);
            rs_handheld_stamp_step(job, 0, 0, &mut out);
            assert_eq!(out.state, 2);
            rs_handheld_stamp_destroy(job);
        }
    }
    #[test]
    fn ffi_search_slices_match_the_lite_owner() {
        unsafe {
            let mut job = core::ptr::null_mut();
            let mut out = progress();
            assert_eq!(
                rs_handheld_stamp_create(&[3; 32], 1, 8 * 256 + 128, &[4; 32], 8192, &mut job),
                RsHandheldStatus::Ok
            );
            for _ in 0..250 {
                rs_handheld_stamp_step(job, 4, 0, &mut out);
            }
            assert_eq!((out.state, out.attempts), (1, 0));
            for _ in 0..512 {
                rs_handheld_stamp_step(job, 0, 16, &mut out);
                if out.state == 2 {
                    break;
                }
            }
            let mut trusted =
                StampSearch::new([3; 32], StampKind::Propagation, 8.5, [4; 32], 8192).unwrap();
            trusted.step(1000, 0);
            let expected = trusted.step(0, 8192);
            assert_eq!(
                expected,
                Progress::Complete {
                    stamp: out.stamp,
                    value: u32::from(out.value_fp)
                }
            );
            assert_eq!(out.attempts, trusted.attempts());
            rs_handheld_stamp_destroy(job);
        }
    }
}
