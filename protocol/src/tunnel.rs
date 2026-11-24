//! The TCP owner keeps the connection generation and I/O. Rust owns wire validation.
use super::*;
use rns_lite_core::tunnel;

#[repr(C)]
pub struct RsHandheldTunnelPeer {
    identity: [u8; 16],
    destination_cost_fp: u16,
    path_cost_fp: u16,
    transport: u8,
    has_costs: u8,
}

/// Build the client's extended synthesis with the node's advertised costs.
/// # Safety
/// All pointers are valid for their declared sizes and disjoint; `ctx` is live.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_rns_tcp_synthesis(
    ctx: *const RsHandheldRns,
    interface: *const u8,
    interface_len: usize,
    random_hash: *const [u8; 16],
    out: *mut u8,
    capacity: usize,
    length: *mut usize,
) -> RsHandheldStatus {
    guard(|| {
        if ctx.is_null()
            || interface.is_null()
            || !(1..=320).contains(&interface_len)
            || random_hash.is_null()
            || out.is_null()
            || length.is_null()
            || capacity > 500
        {
            return RsHandheldStatus::ErrInvalidArg;
        }
        let ctx = unsafe { &*ctx };
        let (Some(identity), Some(node)) = (&ctx.identity, ctx.node) else {
            return RsHandheldStatus::ErrNotReady;
        };
        let policy = unsafe { node.as_ref() }.stamp_policy();
        if !policy.stamp_destinations {
            return RsHandheldStatus::ErrUnsupported;
        }
        let interface = unsafe { core::slice::from_raw_parts(interface, interface_len) };
        let Ok(interface) = core::str::from_utf8(interface) else {
            return RsHandheldStatus::ErrInvalidArg;
        };
        let output = unsafe { core::slice::from_raw_parts_mut(out, capacity) };
        match tunnel::build_extended_synthesis(
            identity,
            &tunnel::interface_hash(interface),
            unsafe { &*random_hash },
            policy.destination_cost_fp,
            policy.pr_cost_fp,
            output,
        ) {
            Ok(n) => {
                unsafe { *length = n };
                RsHandheldStatus::Ok
            }
            Err(_) => RsHandheldStatus::ErrCapacity,
        }
    })
}

/// Authenticate a peer synthesis. `ErrUnsupported` is normal non-synthesis traffic.
/// # Safety
/// `raw` has `length` readable bytes, `out` is writable and disjoint.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rs_handheld_rns_tcp_synthesis_parse(
    raw: *const u8,
    length: usize,
    out: *mut RsHandheldTunnelPeer,
) -> RsHandheldStatus {
    guard(|| {
        if raw.is_null() || out.is_null() || !(1..=500).contains(&length) {
            return RsHandheldStatus::ErrInvalidArg;
        }
        match tunnel::parse_synthesis(unsafe { core::slice::from_raw_parts(raw, length) }) {
            Ok(Some(peer)) => {
                let [destination_cost_fp, path_cost_fp] = peer.costs.unwrap_or([0; 2]);
                unsafe {
                    *out = RsHandheldTunnelPeer {
                        identity: peer.identity,
                        destination_cost_fp,
                        path_cost_fp,
                        transport: u8::from(peer.transport),
                        has_costs: u8::from(peer.costs.is_some()),
                    }
                };
                RsHandheldStatus::Ok
            }
            Ok(None) => RsHandheldStatus::ErrUnsupported,
            Err(_) => RsHandheldStatus::ErrCrypto,
        }
    })
}
