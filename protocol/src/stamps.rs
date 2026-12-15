//! One explicitly owned, fallibly allocated proof-of-work job per firmware owner.
use super::*;
use lxmf_lite_core::stamp::{Progress, StampSearch, non_expanded_value};
use rns_lite_core::stamps::{
    NetworkStampSearch, Progress as NetworkProgress, STAMP_COST_CAP_FP, StampTarget,
    stamp_value_fp_from_hash, target_from_fp,
};

/// SHA-256 of one 64-byte message (`material || nonce`), supplied by firmware
/// to run the search on a hardware hash engine.
pub type RsHandheldSha256Block = unsafe extern "C" fn(block: *const u8, digest: *mut u8);

pub struct RsHandheldStamp {
    search: MessageSearch,
}
const _: () = assert!(core::mem::size_of::<RsHandheldStamp>() <= 384);

enum MessageSearch {
    Software(StampSearch),
    /// The same nonce walk as [`StampSearch`]; a found stamp is re-checked in software.
    Hardware {
        block: [u8; 64],
        target: StampTarget,
        cost_fp: u16,
        attempts: u64,
        hash: RsHandheldSha256Block,
        progress: Progress,
    },
}

/// Highest stamp cost a job accepts: 100.0, the most upstream generates.
pub const RS_HANDHELD_STAMP_COST_MAX_FP: u16 = STAMP_COST_CAP_FP;
/// Most nonces one step may try.
pub const RS_HANDHELD_STAMP_STEP_MAX: u32 = 16_384;

#[repr(C)]
pub struct RsHandheldStampProgress {
    pub attempts: u64,
    pub stamp: [u8; 32],
    /// Stamp value in 8.8 fixed point, saturated at `u16::MAX`.
    pub value_fp: u16,
    /// 1 searching, 2 complete, 3 exhausted, 4 cancelled.
    pub state: u8,
}

impl RsHandheldStampProgress {
    const fn searching() -> Self {
        Self {
            attempts: 0,
            stamp: [0; 32],
            value_fp: 0,
            state: 1,
        }
    }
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
        let mut result = RsHandheldStampProgress::searching();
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

/// Start a job over `material` (message ID or transient ID) for `cost_fp`, a cost in 8.8
/// fixed point (256 per unit, at most 100.0). `hash`, when given, hashes each candidate on a
/// hardware engine. The runtime limits elapsed time and destroys the job on every exit.
/// No ephemeral encryption key or plaintext is retained in this job.
///
/// # Safety
/// `material`/`seed` read 32 bytes; `out` writes a new owned pointer. Regions
/// must be non-null and disjoint. Seed is fresh CSPRNG entropy. Destroy exactly
/// once; serialize all job calls. Refusal leaves `out` unchanged.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_stamp_create(
    material: *const [u8; 32],
    cost_fp: u16,
    seed: *const [u8; 32],
    hash: Option<RsHandheldSha256Block>,
    out: *mut *mut RsHandheldStamp,
) -> RsHandheldStatus {
    guard(|| {
        if material.is_null() || seed.is_null() || out.is_null() {
            return RsHandheldStatus::ErrInvalidArg;
        }
        if cost_fp > RS_HANDHELD_STAMP_COST_MAX_FP {
            return RsHandheldStatus::ErrUnsupported;
        }
        // SAFETY: checked 32-byte inputs.
        let (material, seed) = unsafe { (*material, *seed) };
        let search = match hash {
            None => match StampSearch::new_fp(material, cost_fp, seed, u64::MAX) {
                Ok(search) => MessageSearch::Software(search),
                Err(_) => return RsHandheldStatus::ErrUnsupported,
            },
            Some(hash) => {
                let Ok(target) = target_from_fp(cost_fp) else {
                    return RsHandheldStatus::ErrUnsupported;
                };
                let mut block = [0; 64];
                block[..32].copy_from_slice(&material);
                block[32..].copy_from_slice(&seed);
                MessageSearch::Hardware {
                    block,
                    target,
                    cost_fp,
                    attempts: 0,
                    hash,
                    progress: Progress::Searching { attempts: 0 },
                }
            }
        };
        let layout = core::alloc::Layout::new::<RsHandheldStamp>();
        // SAFETY: nonzero layout; initialize before exposing the fallible allocation.
        let raw = unsafe { alloc::alloc::alloc(layout) } as *mut RsHandheldStamp;
        if raw.is_null() {
            return RsHandheldStatus::ErrCapacity;
        }
        unsafe {
            raw.write(RsHandheldStamp { search });
            *out = raw;
        }
        RsHandheldStatus::Ok
    })
}

impl MessageSearch {
    fn attempts(&self) -> u64 {
        match self {
            Self::Software(search) => search.attempts(),
            Self::Hardware { attempts, .. } => *attempts,
        }
    }

    fn cancel(&mut self) {
        match self {
            Self::Software(search) => search.cancel(),
            Self::Hardware { progress, .. } => {
                if matches!(progress, Progress::Searching { .. }) {
                    *progress = Progress::Cancelled;
                }
            }
        }
    }

    /// `None` when a hardware hash met the target but the software check refused it.
    fn step(&mut self, budget: u32) -> Option<Progress> {
        let Self::Hardware {
            block,
            target,
            cost_fp,
            attempts,
            hash,
            progress,
        } = self
        else {
            let Self::Software(search) = self else {
                unreachable!()
            };
            return Some(search.step(budget));
        };
        if !matches!(progress, Progress::Searching { .. }) {
            return Some(*progress);
        }
        let mut digest = [0u8; 32];
        for _ in 0..budget {
            // SAFETY: the firmware hash reads 64 bytes and writes 32.
            unsafe { hash(block.as_ptr(), digest.as_mut_ptr()) };
            *attempts += 1;
            if target.accepts(&digest) {
                let material: [u8; 32] = block[..32].try_into().unwrap();
                let nonce: [u8; 32] = block[32..].try_into().unwrap();
                let value = non_expanded_value(&material, &nonce, *cost_fp)?;
                debug_assert_eq!(value, stamp_value_fp_from_hash(&digest));
                *progress = Progress::Complete {
                    stamp: nonce,
                    value,
                };
                return Some(*progress);
            }
            for byte in block[32..].iter_mut().rev() {
                let (next, carry) = byte.overflowing_add(1);
                *byte = next;
                if !carry {
                    break;
                }
            }
        }
        *progress = Progress::Searching {
            attempts: *attempts,
        };
        Some(*progress)
    }
}

/// Try at most `RS_HANDHELD_STAMP_STEP_MAX` nonces. Firmware sizes slices by elapsed
/// time; operation counts alone make no claim about ESP32 throughput. A zero budget
/// inspects progress. `ErrInternal` means a hardware hash disagreed with software.
///
/// # Safety
/// `job` is live, exclusively owned; `out` writes a disjoint aligned progress.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_stamp_step(
    job: *mut RsHandheldStamp,
    attempt_budget: u32,
    out: *mut RsHandheldStampProgress,
) -> RsHandheldStatus {
    guard(|| {
        if job.is_null() || out.is_null() || attempt_budget > RS_HANDHELD_STAMP_STEP_MAX {
            return RsHandheldStatus::ErrInvalidArg;
        }
        // SAFETY: caller's live exclusive job and writable disjoint progress.
        let search = unsafe { &mut (*job).search };
        let Some(progress) = search.step(attempt_budget) else {
            return RsHandheldStatus::ErrInternal;
        };
        let mut result = RsHandheldStampProgress {
            attempts: search.attempts(),
            ..RsHandheldStampProgress::searching()
        };
        match progress {
            Progress::Searching { .. } => {}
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
    use sha2::{Digest, Sha256};

    fn progress() -> RsHandheldStampProgress {
        RsHandheldStampProgress {
            state: 99,
            ..RsHandheldStampProgress::searching()
        }
    }

    unsafe extern "C" fn software_block(block: *const u8, digest: *mut u8) {
        let hash = Sha256::digest(unsafe { core::slice::from_raw_parts(block, 64) });
        unsafe { core::ptr::copy_nonoverlapping(hash.as_ptr(), digest, 32) };
    }

    unsafe extern "C" fn broken_block(_: *const u8, digest: *mut u8) {
        unsafe { core::ptr::write_bytes(digest, 0, 32) };
    }

    fn run(job: *mut RsHandheldStamp, slice: u32) -> RsHandheldStampProgress {
        let mut out = progress();
        for _ in 0..100_000 {
            assert_eq!(
                unsafe { rs_handheld_stamp_step(job, slice, &mut out) },
                RsHandheldStatus::Ok
            );
            if out.state != 1 {
                break;
            }
        }
        out
    }

    #[test]
    fn bounded_ffi_work_cancellation_and_free_cost() {
        unsafe {
            let mut job = core::ptr::null_mut();
            let mut out = progress();
            assert_eq!(
                rs_handheld_stamp_create(&[1; 32], 25601, &[2; 32], None, &mut job),
                RsHandheldStatus::ErrUnsupported
            );
            assert!(job.is_null());
            // Upstream's default Offline Inbox cost is accepted.
            assert_eq!(
                rs_handheld_stamp_create(&[1; 32], 5760, &[2; 32], None, &mut job),
                RsHandheldStatus::Ok
            );
            assert_eq!(
                rs_handheld_stamp_step(job, RS_HANDHELD_STAMP_STEP_MAX + 1, &mut out),
                RsHandheldStatus::ErrInvalidArg
            );
            assert_eq!(out.state, 99);
            assert_eq!(
                rs_handheld_stamp_step(job, 16, &mut out),
                RsHandheldStatus::Ok
            );
            assert_eq!((out.state, out.attempts), (1, 16));
            rs_handheld_stamp_cancel(job);
            rs_handheld_stamp_step(job, 1024, &mut out);
            assert_eq!((out.state, out.attempts), (4, 16));
            rs_handheld_stamp_destroy(job);
            // Cost zero completes with the seed on the first attempt.
            assert_eq!(
                rs_handheld_stamp_create(&[1; 32], 0, &[2; 32], None, &mut job),
                RsHandheldStatus::Ok
            );
            rs_handheld_stamp_step(job, 0, &mut out);
            assert_eq!(out.state, 1);
            rs_handheld_stamp_step(job, 1, &mut out);
            assert_eq!((out.state, out.stamp), (2, [2; 32]));
            rs_handheld_stamp_cancel(job);
            rs_handheld_stamp_step(job, 0, &mut out);
            assert_eq!(out.state, 2);
            rs_handheld_stamp_destroy(job);
        }
    }

    #[test]
    fn ffi_search_slices_match_the_lite_owner() {
        let mut trusted = StampSearch::new([3; 32], 8.5, [4; 32], u64::MAX).unwrap();
        let expected = trusted.step(1 << 20);
        for hash in [None, Some(software_block as RsHandheldSha256Block)] {
            for slice in [16, 4096] {
                let mut job = core::ptr::null_mut();
                assert_eq!(
                    unsafe {
                        rs_handheld_stamp_create(&[3; 32], 8 * 256 + 128, &[4; 32], hash, &mut job)
                    },
                    RsHandheldStatus::Ok
                );
                let out = run(job, slice);
                assert_eq!(
                    expected,
                    Progress::Complete {
                        stamp: out.stamp,
                        value: u32::from(out.value_fp)
                    }
                );
                assert_eq!(out.attempts, trusted.attempts());
                unsafe { rs_handheld_stamp_destroy(job) };
            }
        }
    }

    #[test]
    fn a_wrong_hardware_hash_never_yields_a_stamp() {
        let mut job = core::ptr::null_mut();
        let mut out = progress();
        unsafe {
            assert_eq!(
                rs_handheld_stamp_create(&[5; 32], 8 * 256, &[6; 32], Some(broken_block), &mut job),
                RsHandheldStatus::Ok
            );
            assert_eq!(
                rs_handheld_stamp_step(job, 1, &mut out),
                RsHandheldStatus::ErrInternal
            );
            rs_handheld_stamp_destroy(job);
        }
    }
}
