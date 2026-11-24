//! Optional LXMF policy sidecar. The known-key blob keeps its original format.
use super::*;

const ROW: usize = 18;
const MAX_ROWS: usize = 128;
const HEADER: usize = 8;
const CHECKSUM: usize = 4;
const MAGIC: &[u8; 4] = b"RKC1";

fn checksum(bytes: &[u8]) -> u32 {
    bytes.iter().fold(2166136261u32, |hash, byte| {
        (hash ^ u32::from(*byte)).wrapping_mul(16777619)
    })
}

/// Update a known key's policy. The cost is in 8.8 fixed point.
/// # Safety
/// `ctx` is live with an open node, `destination` readable and `changed` writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_rns_known_dest_set_cost(
    ctx: *mut RsHandheldRns,
    destination: *const [u8; 16],
    cost: u16,
    changed: *mut u8,
) -> RsHandheldStatus {
    guard(|| {
        if ctx.is_null() || destination.is_null() || changed.is_null() {
            return RsHandheldStatus::ErrInvalidArg;
        }
        let Some(mut node) = (unsafe { &mut *ctx }).node else {
            return RsHandheldStatus::ErrNotReady;
        };
        let table = &mut unsafe { node.as_mut() }.known_destinations;
        unsafe { *changed = u8::from(table.set_delivery_cost_fp(&*destination, cost)) };
        RsHandheldStatus::Ok
    })
}

/// Read a known cost without refreshing key recency. `ErrNotReady` is unknown.
/// # Safety
/// `ctx` is live with an open node, `destination` readable and `cost` writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_rns_known_dest_cost(
    ctx: *const RsHandheldRns,
    destination: *const [u8; 16],
    cost: *mut u16,
) -> RsHandheldStatus {
    guard(|| {
        if ctx.is_null() || destination.is_null() || cost.is_null() {
            return RsHandheldStatus::ErrInvalidArg;
        }
        let Some(node) = (unsafe { &*ctx }).node else {
            return RsHandheldStatus::ErrNotReady;
        };
        let Some(value) = (unsafe {
            node.as_ref()
                .known_destinations
                .delivery_cost_fp(&*destination)
        }) else {
            return RsHandheldStatus::ErrNotReady;
        };
        unsafe { *cost = value };
        RsHandheldStatus::Ok
    })
}

/// Serialize only policies paired with a currently retained key.
/// # Safety
/// `ctx` is live, `out` has `cap` writable bytes, and `length` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_rns_known_costs_export(
    ctx: *const RsHandheldRns,
    out: *mut u8,
    cap: usize,
    length: *mut usize,
) -> RsHandheldStatus {
    guard(|| {
        if ctx.is_null() || out.is_null() || length.is_null() {
            return RsHandheldStatus::ErrInvalidArg;
        }
        let Some(node) = (unsafe { &*ctx }).node else {
            return RsHandheldStatus::ErrNotReady;
        };
        let table = &unsafe { node.as_ref() }.known_destinations;
        let needed = HEADER + ROW * table.delivery_costs().count() + CHECKSUM;
        if cap < needed {
            return RsHandheldStatus::ErrCapacity;
        }
        let out = unsafe { core::slice::from_raw_parts_mut(out, needed) };
        out[..HEADER].fill(0);
        out[..4].copy_from_slice(MAGIC);
        let mut offset = HEADER;
        for (destination, cost) in table.delivery_costs() {
            out[offset..offset + 16].copy_from_slice(destination);
            out[offset + 16..offset + ROW].copy_from_slice(&cost.to_le_bytes());
            out[4] += 1;
            offset += ROW;
        }
        let sum = checksum(&out[..offset]);
        out[offset..].copy_from_slice(&sum.to_le_bytes());
        unsafe { *length = needed };
        RsHandheldStatus::Ok
    })
}

/// Restore current or legacy policies after loading the key map. Invalid input
/// leaves the live table unchanged. Legacy timestamps are superseded by key lifetime.
/// # Safety
/// `ctx` is live with an open node and `data` has `length` readable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_rns_known_costs_import(
    ctx: *mut RsHandheldRns,
    data: *const u8,
    length: usize,
) -> RsHandheldStatus {
    guard(|| {
        if ctx.is_null()
            || data.is_null()
            || !(HEADER + CHECKSUM..=HEADER + MAX_ROWS * ROW + CHECKSUM).contains(&length)
        {
            return RsHandheldStatus::ErrInvalidArg;
        }
        let Some(mut node) = (unsafe { &mut *ctx }).node else {
            return RsHandheldStatus::ErrNotReady;
        };
        let data = unsafe { core::slice::from_raw_parts(data, length) };
        let (row, max) = match &data[..4] {
            b"RKC1" => (ROW, MAX_ROWS),
            b"RSC1" => (25, 32),
            b"RSC2" => (26, 32),
            _ => return RsHandheldStatus::ErrInvalidArg,
        };
        let count = usize::from(data[4]);
        let end = length - CHECKSUM;
        if count > max
            || data[5..HEADER] != [0; 3]
            || end != HEADER + count * row
            || checksum(&data[..end]).to_le_bytes() != data[end..]
        {
            return RsHandheldStatus::ErrInvalidArg;
        }
        let rows = &data[HEADER..end];
        for (i, entry) in rows.chunks_exact(row).enumerate() {
            if rows[..i * row]
                .chunks_exact(row)
                .any(|prior| prior[..16] == entry[..16])
            {
                return RsHandheldStatus::ErrInvalidArg;
            }
        }
        let table = &mut unsafe { node.as_mut() }.known_destinations;
        for entry in rows.chunks_exact(row) {
            let cost = if row == 25 {
                u16::from(entry[24]) * 256
            } else {
                u16::from_le_bytes(entry[row - 2..].try_into().unwrap())
            };
            table.set_delivery_cost_fp(entry[..16].try_into().unwrap(), cost);
        }
        RsHandheldStatus::Ok
    })
}
