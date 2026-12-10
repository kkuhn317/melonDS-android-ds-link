from pathlib import Path
import sys


driver = Path(sys.argv[1])
source = driver.read_text()
start = source.index("static void rtw_tx_mgmt_pkt_info_update(")
end = source.index("static void rtw_tx_data_pkt_info_update(", start)
function = source[start:end]
marker = "/* Match the previously verified DS Link join replies. */"
if marker not in function:
    rate_line = "\trtw_tx_pkt_info_update_rate(rtwdev, pkt_info, skb, false);"
    replacement = rate_line + """
	/* Match the previously verified DS Link join replies. */
	if (skb_headlen(skb) >= 30 && rtwdev->chip->id == RTW_CHIP_TYPE_8822B &&
	    rtwdev->hci.type == RTW_HCI_TYPE_USB &&
	    IEEE80211_SKB_CB(skb)->band == NL80211_BAND_2GHZ) {
		static const u8 host[] = { 0x00, 0x09, 0xbf, 0x11, 0x22, 0x33 };
		static const u8 client[] = { 0x78, 0xa2, 0xa0, 0xb8, 0x99, 0x37 };
		struct ieee80211_mgmt *mgmt = (struct ieee80211_mgmt *)skb->data;
		bool auth = ieee80211_is_auth(mgmt->frame_control) &&
			    mgmt->u.auth.auth_alg == cpu_to_le16(0) &&
			    mgmt->u.auth.auth_transaction == cpu_to_le16(2) &&
			    mgmt->u.auth.status_code == cpu_to_le16(0);
		bool assoc = ieee80211_is_assoc_resp(mgmt->frame_control) &&
			     mgmt->u.assoc_resp.status_code == cpu_to_le16(0) &&
			     (le16_to_cpu(mgmt->u.assoc_resp.aid) & 0x3fff) == 1;

		if ((auth || assoc) &&
		    ether_addr_equal_unaligned(mgmt->da, client) &&
		    ether_addr_equal_unaligned(mgmt->sa, host) &&
		    ether_addr_equal_unaligned(mgmt->bssid, host)) {
			pkt_info->nav_use_hdr = true;
			pkt_info->rate_id = RTW_RATEID_B_20M;
			pkt_info->rate = DESC_RATE2M;
			pkt_info->use_rate = true;
			pkt_info->dis_rate_fallback = true;
		}
	}"""
    if function.count(rate_line) != 1:
        raise SystemExit("The management descriptor function does not match pinned LKL source")
    driver.write_text(source[:start] + function.replace(rate_line, replacement, 1) + source[end:])
