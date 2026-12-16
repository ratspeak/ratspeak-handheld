//! One explicitly owned, fallibly allocated proof-of-work job per firmware owner.
use super::*;
use curve25519_dalek::edwards::EdwardsPoint;
use curve25519_dalek::scalar::Scalar;
use lxmf_lite_core::stamp::{Progress, StampSearch, non_expanded_value};
use rns_lite_core::stamps::{
    NetworkStampSearch, Progress as NetworkProgress, STAMP_COST_CAP_FP, StampTarget, stamp_hash,
    stamp_valid_fp, stamp_value_fp, stamp_value_fp_from_hash, target_from_fp, workblock_prefix,
};
use sha2::Sha256;
use zeroize::Zeroize;

/// SHA-256 of a short message, supplied by firmware to run searches on a
/// hardware hash engine. Every stamp it finds is re-checked in software.
pub type RsHandheldSha256 = unsafe extern "C" fn(data: *const u8, length: usize, digest: *mut u8);

pub(crate) fn digest(hash: RsHandheldSha256, message: &[u8]) -> [u8; 32] {
    let mut out = [0; 32];
    // SAFETY: the firmware hash reads `message` and writes 32 bytes.
    unsafe { hash(message.as_ptr(), message.len(), out.as_mut_ptr()) };
    out
}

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
        hash: RsHandheldSha256,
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
    /// The same nonce walk on the hardware hash; a found stamp is re-checked in software.
    DestinationHardware {
        message: [u8; 104],
        target: StampTarget,
        cost_fp: u16,
        attempts: u64,
        hash: RsHandheldSha256,
        found: Option<u32>,
    },
    Link(Box<LinkKeySearch>),
    /// The path-request stamper's search over `destination || tag`, on the hardware hash when
    /// given; a hit is re-checked in software.
    PathRequest {
        search: NetworkStampSearch,
        material: [u8; 32],
        nonce: [u8; 14],
        hash: Option<RsHandheldSha256>,
    },
}

/// Link-request key search over `k, k + s, k + 2s, …` from a random clamped `k` with a secret
/// stride `s = 8·r`, `r` uniform in `[1, 2^128)`: each candidate's point is the previous one plus
/// `s·B`, and a batch shares one field inversion on the way to Montgomery `u`, instead of a
/// basepoint multiplication per key. The stride is secret so that an observer of the published
/// key cannot walk to its neighbours and see where the search started. Keys stay clamped, so
/// X25519 uses them as they are; the first hit ends the search (one key per walk), and the key is
/// re-derived and its stamp re-checked with the Lite validator.
pub struct LinkKeySearch {
    material: [u8; DESTINATION_LENGTH + 32],
    prefix: Sha256,
    next: [u8; 32],
    stride: [u8; 32],
    point: Option<EdwardsPoint>,
    step: EdwardsPoint,
    // Heap, not inline: a batch of points is 2.5 KB, and the search is built and stepped on the
    // firmware's 8 KB stamp-worker stack.
    points: Box<[EdwardsPoint]>,
    target: StampTarget,
    cost_fp: u16,
    attempts: u64,
    hash: Option<RsHandheldSha256>,
    found: Option<([u8; 32], u32)>,
}

impl Drop for LinkKeySearch {
    fn drop(&mut self) {
        self.next.zeroize();
        self.stride.zeroize();
        self.step.zeroize();
        self.point.zeroize();
        self.points.iter_mut().for_each(Zeroize::zeroize);
        if let Some((key, _)) = &mut self.found {
            key.zeroize();
        }
    }
}

// The firmware builds and steps these on its 8 KB stamp-worker stack: keep them small.
const _: () = assert!(core::mem::size_of::<LinkKeySearch>() <= 1024);
const _: () = assert!(core::mem::size_of::<RsHandheldNetworkStamp>() <= 512);

/// Candidates sharing one inversion (`RS_HANDHELD_LINK_BATCH`); firmware steps whole batches.
pub const LINK_BATCH: usize = 16;

/// `key + count·stride` when it stays a clamped X25519 scalar (bit 254 set, bit 255 clear;
/// the stride is a multiple of 8, so the low bits stay clear).
fn advance_clamped(key: &[u8; 32], stride: &[u8; 32], count: usize) -> Option<[u8; 32]> {
    let mut out = *key;
    for _ in 0..count {
        let mut carry = 0u16;
        for (byte, add) in out.iter_mut().zip(stride) {
            let sum = u16::from(*byte) + u16::from(*add) + carry;
            *byte = sum as u8;
            carry = sum >> 8;
        }
        if carry != 0 {
            out.zeroize();
            return None;
        }
    }
    if out[31] & 0xc0 == 0x40 {
        Some(out)
    } else {
        out.zeroize();
        None
    }
}

impl LinkKeySearch {
    fn new(
        destination: &[u8; DESTINATION_LENGTH],
        ed25519_seed: &[u8; 32],
        cost_fp: u16,
        hash: Option<RsHandheldSha256>,
    ) -> Option<Self> {
        let ed_pub = ed25519_dalek::SigningKey::from_bytes(ed25519_seed).verifying_key();
        let material = rns_link::link_stamp_material(destination, ed_pub.as_bytes());
        Some(Self {
            prefix: workblock_prefix(&material),
            material,
            next: [0; 32],
            stride: [0; 32],
            point: None,
            step: EdwardsPoint::default(),
            points: alloc::vec![EdwardsPoint::default(); LINK_BATCH].into_boxed_slice(),
            target: target_from_fp(cost_fp).ok()?,
            cost_fp,
            attempts: 0,
            hash,
            found: None,
        })
    }

    /// A fresh random start and a fresh secret stride.
    fn reseed(&mut self, fill: &mut dyn FnMut(&mut [u8; 32])) {
        let mut random = [0u8; 32];
        loop {
            fill(&mut random);
            if random[..16].iter().any(|byte| *byte != 0) {
                break;
            }
        }
        // s = 8·r for the 128-bit r in the first half.
        self.stride = [0; 32];
        let mut carry = 0u8;
        for (out, byte) in self.stride.iter_mut().zip(&random[..16]) {
            *out = (*byte << 3) | carry;
            carry = *byte >> 5;
        }
        self.stride[16] = carry;
        random.zeroize();
        let mut stride = Scalar::from_bytes_mod_order(self.stride);
        self.step = EdwardsPoint::mul_base(&stride);
        stride.zeroize();
        fill(&mut self.next);
        self.next[0] &= 248;
        self.next[31] = (self.next[31] & 127) | 64;
        self.point = Some(EdwardsPoint::mul_base_clamped(self.next));
    }

    fn step(&mut self, budget: u32, fill: &mut dyn FnMut(&mut [u8; 32])) -> Option<()> {
        let mut left = budget as usize;
        while left > 0 && self.found.is_none() {
            let count = left.min(LINK_BATCH);
            let after = advance_clamped(&self.next, &self.stride, count);
            let (Some(first), Some(after)) = (self.point, after) else {
                self.reseed(fill);
                continue;
            };
            let points = &mut self.points;
            points[0] = first;
            for i in 1..count {
                points[i] = points[i - 1] + self.step;
            }
            let keys = EdwardsPoint::to_montgomery_batch(&points[..count]);
            for (i, public) in keys.iter().enumerate() {
                let public = public.as_bytes();
                let hash = match self.hash {
                    Some(hash) => {
                        let mut message = [0u8; DESTINATION_LENGTH + 64];
                        message[..self.material.len()].copy_from_slice(&self.material);
                        message[self.material.len()..].copy_from_slice(public);
                        digest(hash, &message)
                    }
                    None => stamp_hash(&self.prefix, public),
                };
                self.attempts += 1;
                if self.target.accepts(&hash) {
                    let mut key = advance_clamped(&self.next, &self.stride, i)?;
                    let derived =
                        x25519_dalek::PublicKey::from(&x25519_dalek::StaticSecret::from(key));
                    if derived.as_bytes() != public
                        || !stamp_valid_fp(public, self.cost_fp, &self.material).unwrap_or(false)
                    {
                        key.zeroize();
                        return None;
                    }
                    self.found = Some((key, stamp_value_fp(&self.material, public)));
                    break;
                }
            }
            self.point = Some(self.points[count - 1] + self.step);
            self.next = after;
            left -= count;
        }
        Some(())
    }
}

/// Start a detached destination stamp (kind 0, 90 bytes of public material), a Link key search
/// (kind 1, 16-byte destination in the material buffer) or a path-request stamp (kind 2, the
/// 32 bytes `destination || tag`). The seed is an initial nonce for kinds 0 and 2 and an
/// Ed25519 private seed for kind 1.
/// `hash`, when given, runs every candidate through the firmware's hardware hash.
/// # Safety
/// `material` and `seed` are readable for the declared sizes; `out` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_network_stamp_create(
    kind: u8,
    material: *const [u8; 90],
    cost_fp: u16,
    seed: *const [u8; 32],
    hash: Option<RsHandheldSha256>,
    out: *mut *mut RsHandheldNetworkStamp,
) -> RsHandheldStatus {
    guard(|| {
        if material.is_null() || seed.is_null() || out.is_null() || kind > 2 {
            return RsHandheldStatus::ErrInvalidArg;
        }
        let material = unsafe { &*material };
        let seed = unsafe { &*seed };
        let search = match (kind, hash) {
            (0, None) => {
                let Ok(search) = NetworkStampSearch::new(material, cost_fp, u64::MAX) else {
                    return RsHandheldStatus::ErrUnsupported;
                };
                NetworkSearch::Destination {
                    search,
                    nonce: seed[..14].try_into().unwrap(),
                }
            }
            (0, Some(hash)) => {
                let Ok(target) = target_from_fp(cost_fp) else {
                    return RsHandheldStatus::ErrUnsupported;
                };
                let mut message = [0; 104];
                message[..90].copy_from_slice(material);
                message[90..].copy_from_slice(&seed[..14]);
                NetworkSearch::DestinationHardware {
                    message,
                    target,
                    cost_fp,
                    attempts: 0,
                    hash,
                    found: None,
                }
            }
            (2, hash) => {
                let path: [u8; 32] = material[..32].try_into().unwrap();
                let Ok(search) = NetworkStampSearch::new(&path, cost_fp, u64::MAX) else {
                    return RsHandheldStatus::ErrUnsupported;
                };
                NetworkSearch::PathRequest {
                    search,
                    material: path,
                    nonce: seed[..14].try_into().unwrap(),
                    hash,
                }
            }
            _ => {
                let destination = material[..16].try_into().unwrap();
                let Some(search) = LinkKeySearch::new(destination, seed, cost_fp, hash) else {
                    return RsHandheldStatus::ErrUnsupported;
                };
                NetworkSearch::Link(Box::new(search))
            }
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

fn next_nonce(nonce: &mut [u8]) {
    let next = u64::from_le_bytes(nonce[..8].try_into().unwrap()).wrapping_add(1);
    nonce[..8].copy_from_slice(&next.to_le_bytes());
}

/// Step a network search. For a completed Link job, `stamp` holds the ephemeral
/// X25519 private key. Keep it confidential and wipe it after use. `ErrInternal`
/// means a hardware hash disagreed with software; destroy the job.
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
        if job.is_null() || out.is_null() || attempts > RS_HANDHELD_STAMP_STEP_MAX {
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
                    next_nonce(nonce);
                });
                if let NetworkProgress::Complete { value_fp, stamp } = progress {
                    complete(value_fp, &stamp);
                }
                result.attempts = search.attempts();
            }
            NetworkSearch::DestinationHardware {
                message,
                target,
                cost_fp,
                attempts: tried,
                hash,
                found,
            } => {
                for _ in 0..attempts {
                    if found.is_some() {
                        break;
                    }
                    let candidate = digest(*hash, message.as_slice());
                    *tried += 1;
                    if target.accepts(&candidate) {
                        let (material, nonce) = message.split_at(90);
                        if !stamp_valid_fp(nonce, *cost_fp, material).unwrap_or(false) {
                            return RsHandheldStatus::ErrInternal;
                        }
                        *found = Some(stamp_value_fp(material, nonce));
                        break;
                    }
                    next_nonce(&mut message[90..]);
                }
                if let Some(value_fp) = *found {
                    complete(value_fp, &message[90..]);
                }
                result.attempts = *tried;
            }
            NetworkSearch::PathRequest {
                search,
                material,
                nonce,
                hash,
            } => {
                let next = |candidate: &mut [u8; 14]| {
                    *candidate = *nonce;
                    next_nonce(nonce);
                };
                let progress = match hash {
                    Some(hash) => {
                        let mut message = [0; 46];
                        message[..32].copy_from_slice(material);
                        let progress = search.step_digest(attempts, next, |candidate| {
                            message[32..].copy_from_slice(candidate);
                            digest(*hash, &message)
                        });
                        let Ok(progress) = progress else {
                            return RsHandheldStatus::ErrInternal;
                        };
                        progress
                    }
                    None => search.step(attempts, next),
                };
                if let NetworkProgress::Complete { value_fp, stamp } = progress {
                    complete(value_fp, &stamp);
                }
                result.attempts = search.attempts();
            }
            NetworkSearch::Link(search) => {
                let Some(fill) = fill else {
                    return RsHandheldStatus::ErrInvalidArg;
                };
                let mut fill = |candidate: &mut [u8; 32]| unsafe {
                    fill(candidate.as_mut_ptr(), candidate.len());
                };
                if search.step(attempts, &mut fill).is_none() {
                    return RsHandheldStatus::ErrInternal;
                }
                if let Some((key, value_fp)) = &search.found {
                    complete(*value_fp, key);
                }
                result.attempts = search.attempts;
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
    hash: Option<RsHandheldSha256>,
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
        for _ in 0..budget {
            let digest = digest(*hash, block);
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
    use sha2::Digest;

    fn progress() -> RsHandheldStampProgress {
        RsHandheldStampProgress {
            state: 99,
            ..RsHandheldStampProgress::searching()
        }
    }

    unsafe extern "C" fn software_block(data: *const u8, length: usize, digest: *mut u8) {
        let hash = Sha256::digest(unsafe { core::slice::from_raw_parts(data, length) });
        unsafe { core::ptr::copy_nonoverlapping(hash.as_ptr(), digest, 32) };
    }

    unsafe extern "C" fn broken_block(_: *const u8, _: usize, digest: *mut u8) {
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
        for hash in [None, Some(software_block as RsHandheldSha256)] {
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

    unsafe extern "C" fn counter_fill(out: *mut u8, length: usize) {
        static NEXT: core::sync::atomic::AtomicU8 = core::sync::atomic::AtomicU8::new(1);
        let byte = NEXT.fetch_add(1, core::sync::atomic::Ordering::Relaxed);
        unsafe { core::ptr::write_bytes(out, byte, length) };
    }

    fn network(
        kind: u8,
        material: &[u8; 90],
        cost_fp: u16,
        seed: &[u8; 32],
        hash: Option<RsHandheldSha256>,
    ) -> RsHandheldStampProgress {
        let mut job = core::ptr::null_mut();
        let mut out = progress();
        unsafe {
            assert_eq!(
                rs_handheld_network_stamp_create(kind, material, cost_fp, seed, hash, &mut job),
                RsHandheldStatus::Ok
            );
            for _ in 0..100_000 {
                assert_eq!(
                    rs_handheld_network_stamp_step(job, 64, Some(counter_fill), &mut out),
                    RsHandheldStatus::Ok
                );
                if out.state == 2 {
                    break;
                }
            }
            rs_handheld_network_stamp_destroy(job);
        }
        assert_eq!(out.state, 2);
        out
    }

    #[test]
    fn hardware_destination_search_walks_the_lite_nonces() {
        let material = [0x5a; 90];
        let software = network(0, &material, 10 * 256, &[9; 32], None);
        let hardware = network(0, &material, 10 * 256, &[9; 32], Some(software_block));
        assert_eq!(
            (software.stamp, software.attempts, software.value_fp),
            (hardware.stamp, hardware.attempts, hardware.value_fp)
        );
        assert!(stamp_valid_fp(&hardware.stamp[..14], 10 * 256, &material).unwrap());
    }

    #[test]
    fn path_request_search_walks_the_same_nonces_on_either_hash() {
        let mut material = [0u8; 90];
        material[..32].copy_from_slice(&[0x6c; 32]);
        let software = network(2, &material, 10 * 256, &[3; 32], None);
        let hardware = network(2, &material, 10 * 256, &[3; 32], Some(software_block));
        assert_eq!(
            (software.stamp, software.attempts, software.value_fp),
            (hardware.stamp, hardware.attempts, hardware.value_fp)
        );
        assert!(stamp_valid_fp(&hardware.stamp[..14], 10 * 256, &material[..32]).unwrap());
        let mut job = core::ptr::null_mut();
        let mut out = progress();
        unsafe {
            assert_eq!(
                rs_handheld_network_stamp_create(
                    2,
                    &material,
                    10 * 256,
                    &[3; 32],
                    Some(broken_block),
                    &mut job
                ),
                RsHandheldStatus::Ok
            );
            assert_eq!(
                rs_handheld_network_stamp_step(job, 1, None, &mut out),
                RsHandheldStatus::ErrInternal
            );
            rs_handheld_network_stamp_destroy(job);
        }
    }

    #[test]
    fn stepped_link_keys_are_clamped_x25519_keys_that_meet_the_cost() {
        let destination = [0x33u8; 16];
        let ed_seed = [0x44u8; 32];
        let mut material = [0u8; 90];
        material[..16].copy_from_slice(&destination);
        for hash in [None, Some(software_block as RsHandheldSha256)] {
            let mut job = core::ptr::null_mut();
            let mut out = progress();
            unsafe {
                assert_eq!(
                    rs_handheld_network_stamp_create(
                        1,
                        &material,
                        8 * 256,
                        &ed_seed,
                        hash,
                        &mut job
                    ),
                    RsHandheldStatus::Ok
                );
                while out.state != 2 {
                    assert_eq!(
                        rs_handheld_network_stamp_step(job, 64, Some(counter_fill), &mut out),
                        RsHandheldStatus::Ok
                    );
                }
                rs_handheld_network_stamp_destroy(job);
            }
            let key = out.stamp;
            assert_eq!((key[0] & 7, key[31] & 0xc0), (0, 0x40));
            // The request built from the key passes the Lite responder check.
            let mut request = [0u8; RS_HANDHELD_LINK_REQUEST_LEN];
            let mut length = 0;
            unsafe {
                rs_handheld_rns_link_request_build(
                    &key,
                    &ed_seed,
                    1,
                    500,
                    request.as_mut_ptr(),
                    request.len(),
                    &mut length,
                )
            };
            assert!(rns_link::link_request_stamp_valid(
                &destination,
                &request[..length],
                8 * 256
            ));
            assert_eq!(
                Some(u32::from(out.value_fp)),
                rns_link::link_request_stamp_value_fp(&destination, &request[..length])
            );
        }
    }

    #[test]
    fn clamped_key_steps_stop_before_leaving_the_clamped_range() {
        let mut key = [0u8; 32];
        key[31] = 0x40;
        let mut stride = [0u8; 32];
        stride[0] = 8;
        stride[16] = 1;
        let next = advance_clamped(&key, &stride, 3).unwrap();
        assert_eq!((next[0], next[16], next[31]), (24, 3, 0x40));
        let mut top = [0xffu8; 32];
        top[0] = 0xf8;
        top[31] = 0x7f;
        assert!(advance_clamped(&top, &stride, 1).is_none());
    }

    #[test]
    fn each_search_draws_its_own_secret_stride() {
        let mut material = [0u8; 90];
        material[..16].copy_from_slice(&[0x77; 16]);
        let strides: Vec<[u8; 32]> = (0..2)
            .map(|n| {
                let mut search = LinkKeySearch::new(&[0x77; 16], &[n; 32], 25600, None).unwrap();
                let mut fill = |out: &mut [u8; 32]| unsafe { counter_fill(out.as_mut_ptr(), 32) };
                search.step(16, &mut fill).unwrap();
                let stride = search.stride;
                assert_eq!(stride[0] & 7, 0);
                assert!(stride[17..].iter().all(|byte| *byte == 0));
                stride
            })
            .collect();
        assert_ne!(strides[0], strides[1]);
    }
}
