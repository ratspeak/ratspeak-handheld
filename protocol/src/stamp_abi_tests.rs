//! Announce stamps, fixed-point costs and path-request outcomes through the C ABI.
//! Announces come from the upstream-generated Lite fixture (RNS 1.6.0, LXMF 1.3.0).
use super::tests::{loaded_ctx, open_transport_into, take_test_outbound};
use super::*;

const FIXTURE: &str = include_str!("../../../rsLXMFLite/tests/fixtures/stamped-announces.json");

fn unhex(s: &str) -> Vec<u8> {
    (0..s.len() / 2)
        .map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap())
        .collect()
}

/// Every `"key": "hex"` value in fixture order.
fn fixture_hex(key: &str) -> Vec<Vec<u8>> {
    let needle = format!("\"{key}\": \"");
    FIXTURE
        .match_indices(&needle)
        .map(|(at, _)| {
            let start = at + needle.len();
            let end = start + FIXTURE[start..].find('"').unwrap();
            unhex(&FIXTURE[start..end])
        })
        .collect()
}

fn ingest(ctx: *mut RsHandheldRns, raw: &[u8], now_ms: u64) -> (i32, RsHandheldAnnounceEvent) {
    let mut action = -1;
    let mut event: RsHandheldAnnounceEvent = unsafe { std::mem::zeroed() };
    assert_eq!(
        unsafe {
            rs_handheld_rns_packet_ingest(
                ctx,
                raw.as_ptr(),
                raw.len(),
                1,
                now_ms,
                &mut action,
                &mut event,
                core::ptr::null_mut(),
            )
        },
        RsHandheldStatus::Ok
    );
    (action, event)
}

fn event_app_data(event: &RsHandheldAnnounceEvent) -> &[u8] {
    &event.app_data[..event.app_data_len as usize]
}

fn delivery_cost(data: &[u8]) -> (u8, u16) {
    let (mut known, mut cost) = (9, 9);
    assert_eq!(
        unsafe { rs_handheld_lxmf_delivery_cost(data.as_ptr(), data.len(), &mut known, &mut cost) },
        RsHandheldStatus::Ok
    );
    (known, cost)
}

#[test]
fn stamped_announce_event_carries_the_app_data_upstream_remembers() {
    let raws = fixture_hex("raw");
    let stripped = fixture_hex("app_data");
    // Delivery 8.5, 16 and nil costs (LXMF.py:183-196@1.3.0), as fixed point.
    let costs = [(1, 2176), (1, 4096), (1, 0)];
    let ctx = loaded_ctx();
    let _node = open_transport_into(ctx, 0);
    for (i, expected_cost) in costs.into_iter().enumerate() {
        let (action, event) = ingest(ctx, &raws[i], 1000 + i as u64);
        assert!(action >= 0);
        assert_eq!(event_app_data(&event), &stripped[i][..], "delivery {i}");
        assert_eq!(delivery_cost(event_app_data(&event)), expected_cost);

        // The same app_data announced without a stamp reaches the event byte for byte.
        let view = PacketView::parse(&raws[i]).unwrap();
        let mut unstamped = RsHandheldAnnounceEvent { ..event };
        let peer = LocalIdentity::from_private_key(&[0x70 + i as u8; 64]);
        let dest = peer.destination_hash(LXMF_DELIVERY_NAME);
        let mut payload = [0u8; 600];
        let rh = compose_random_hash(&[i as u8; 5], 1_700_000_000);
        let n = peer
            .create_announce_named(LXMF_DELIVERY_NAME, &rh, None, &stripped[i], &mut payload)
            .unwrap();
        let cost = Some(StampPolicy::DEFAULT.destination_cost_fp);
        assert_eq!(
            fill_announce_event(&payload[..n], &dest, false, None, cost, &mut unstamped),
            RsHandheldStatus::Ok
        );
        assert_eq!(event_app_data(&unstamped), event_app_data(&event));

        // With stamps unchecked, or below the required value, the extension stays.
        let mut raw_event = RsHandheldAnnounceEvent { ..event };
        let announce_dest = view.header.destination_hash;
        let ratchet = view.header.flags.context_flag;
        assert_eq!(
            fill_announce_event(
                view.payload,
                &announce_dest,
                ratchet,
                None,
                None,
                &mut raw_event
            ),
            RsHandheldStatus::Ok
        );
        assert_eq!(
            event_app_data(&raw_event).len(),
            stripped[i].len() + rns_lite_core::identity::ANNOUNCE_EXT_LENGTH
        );
        assert_eq!(
            fill_announce_event(
                view.payload,
                &announce_dest,
                ratchet,
                None,
                Some(25600),
                &mut raw_event
            ),
            RsHandheldStatus::Ok
        );
        assert_eq!(
            &event_app_data(&raw_event)[..stripped[i].len()],
            &stripped[i][..]
        );
        assert_ne!(event_app_data(&raw_event).len(), stripped[i].len());
    }
    unsafe { rs_handheld_rns_shutdown(ctx) };
}

#[test]
fn stamped_propagation_announce_carries_fractional_costs_through_the_c_struct() {
    let raws = fixture_hex("raw");
    let ctx = loaded_ctx();
    let _node = open_transport_into(ctx, 0);
    let (action, event) = ingest(ctx, &raws[3], 1000);
    assert_eq!(action, transport::INGEST_ANNOUNCE_PROPAGATION);
    let mut node: RsHandheldPropagationNode = unsafe { std::mem::zeroed() };
    assert_eq!(
        unsafe {
            rs_handheld_lxmf_propagation_node(
                event.app_data.as_ptr(),
                event.app_data_len as usize,
                &mut node,
            )
        },
        RsHandheldStatus::Ok
    );
    // propagation_cost=16.25, flexibility 3.0, peering 18.5 from the fractional slot 7
    // (LXMF.py:239-269@1.3.0, LXMRouter.py:494-519@1.3.0).
    assert_eq!(
        (node.stamp_cost_fp, node.stamp_flex_fp, node.peering_cost_fp),
        (16 * 256 + 64, 3 * 256, 18 * 256 + 128)
    );
    assert_eq!(
        (node.timebase, node.enabled, node.transfer_limit_kb),
        (1794294346, 1, 256)
    );
    unsafe { rs_handheld_rns_shutdown(ctx) };
}

#[test]
fn path_request_outcomes_map_to_firmware_statuses() {
    let ctx = loaded_ctx();
    let _node = open_transport_into(ctx, 0);
    let dest = [0x11u8; 16];
    assert_eq!(
        unsafe { rs_handheld_rns_request_path(ctx, &dest, &[1; 16], 1, 1000) },
        RsHandheldStatus::Ok
    );
    let mut out = [0u8; 600];
    let (mut len, mut iface, mut reason) = (0usize, 0u8, -1);
    assert_eq!(
        unsafe {
            take_test_outbound(
                ctx,
                out.as_mut_ptr(),
                out.len(),
                &mut len,
                &mut iface,
                &mut reason,
            )
        },
        RsHandheldStatus::Ok
    );

    // Under `stamp_prs` nothing is sent until a stamp exists (Transport.py:3706-3720@1.6.0).
    let node = unsafe { (*ctx).node.unwrap().as_mut() };
    let mut policy = node.stamp_policy();
    policy.stamp_prs = true;
    node.set_stamp_policy(policy);
    let held = unsafe { rs_handheld_rns_request_path(ctx, &dest, &[2; 16], 1, 2000) };
    // The micro profile keeps no stamp queue, so the request is refused for capacity.
    let expected = if ACTIVE_PROFILE == RS_HANDHELD_PROFILE_MICRO {
        RsHandheldStatus::ErrCapacity
    } else {
        RsHandheldStatus::Pending
    };
    assert_eq!(held, expected);
    assert_eq!(node.outbound_len(), 0);
    unsafe { rs_handheld_rns_shutdown(ctx) };
}
