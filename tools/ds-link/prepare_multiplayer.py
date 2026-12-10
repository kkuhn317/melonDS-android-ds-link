from pathlib import Path
import sys


directory = Path(sys.argv[1])
driver = directory / "tx.c"
source = driver.read_text()
marker = "/* DS Link game polls and host acknowledgements. */"
if marker not in source:
    anchor = "\tpkt_info->ldpc = ldpc;\n\n\tif (skb->protocol"
    addition = """	pkt_info->ldpc = ldpc;

	/* DS Link game polls and host acknowledgements. */
	if (rtwdev->hci.type == RTW_HCI_TYPE_USB &&
	    rtwdev->chip->id == RTW_CHIP_TYPE_8822B &&
	    info->band == NL80211_BAND_2GHZ &&
	    (info->flags & IEEE80211_TX_CTL_INJECTED) &&
	    ether_addr_equal_unaligned(hdr->addr2,
				      (const u8[]){ 0, 9, 0xbf, 0x11, 0x22, 0x33 })) {
		u16 type = le16_to_cpu(hdr->frame_control) &
			   (IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE);
		bool poll = type == (IEEE80211_FTYPE_DATA | IEEE80211_STYPE_DATA_CFPOLL);
		bool ack = type == (IEEE80211_FTYPE_DATA | IEEE80211_STYPE_DATA_CFACK);
		if ((poll || ack) && ether_addr_equal_unaligned(hdr->addr1,
		    (const u8[]){ 3, 9, 0xbf, 0, 0, ack ? 3 : 0 })) {
			unsigned int header_len = ieee80211_hdrlen(hdr->frame_control);
			if (poll && !hdr->duration_id && skb_headlen(skb) >= header_len + 4) {
				const u8 *parameters = skb->data + header_len;
				u16 reply_time = parameters[0] | (parameters[1] << 8);
				u16 clients = (parameters[2] | (parameters[3] << 8)) >> 1;
				u32 duration = 240 + (reply_time + 10) * hweight16(clients);
				if (clients && duration <= 0x7fff)
					hdr->duration_id = cpu_to_le16(duration);
			}
			if (poll && hdr->duration_id)
				pkt_info->nav_use_hdr = true;
			if (ack)
				skb->priority = TX_DESC_QSEL_TID6;
			pkt_info->rate = DESC_RATE2M;
			pkt_info->rate_id = RTW_RATEID_B_20M;
			pkt_info->short_gi = true;
			pkt_info->dis_rate_fallback = true;
			pkt_info->use_rate = true;
			return;
		}
	}

	if (skb->protocol"""
    if source.count(anchor) != 1:
        raise SystemExit("Unexpected data descriptor in pinned LKL source")
    driver.write_text(source.replace(anchor, addition, 1))

driver = directory / "usb.c"
source = driver.read_text()
start = source.index("static u8 rtw_usb_tx_queue_mapping_to_qsel(")
end = source.index("static int rtw_usb_tx_write(", start)
function = source[start:end]
marker = "/* Use the normal data queue for DS polls and the voice queue for CF-ACK. */"
if marker not in function:
    anchor = "\tu8 qsel;\n"
    addition = """	u8 qsel;
	u16 type = le16_to_cpu(fc) & (IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE);
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

	/* Use the normal data queue for DS polls and the voice queue for CF-ACK. */
	if ((info->flags & IEEE80211_TX_CTL_INJECTED) &&
	    ether_addr_equal_unaligned(hdr->addr2,
				      (const u8[]){ 0, 9, 0xbf, 0x11, 0x22, 0x33 })) {
		if (type == (IEEE80211_FTYPE_DATA | IEEE80211_STYPE_DATA_CFPOLL) &&
		    ether_addr_equal_unaligned(hdr->addr1, (const u8[]){ 3, 9, 0xbf, 0, 0, 0 }))
			return TX_DESC_QSEL_TID0;
		if (type == (IEEE80211_FTYPE_DATA | IEEE80211_STYPE_DATA_CFACK) &&
		    ether_addr_equal_unaligned(hdr->addr1, (const u8[]){ 3, 9, 0xbf, 0, 0, 3 }))
			return TX_DESC_QSEL_TID6;
	}
"""
    if function.count(anchor) != 1:
        raise SystemExit("Unexpected USB queue selection in pinned LKL source")
    driver.write_text(source[:start] + function.replace(anchor, addition, 1) + source[end:])
