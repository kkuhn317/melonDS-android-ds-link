from pathlib import Path
import sys


driver = Path(sys.argv[1])
source = driver.read_text()
start = source.index("static int rtw_usb_write_data_rsvd_page(")
end = source.index("static int rtw_usb_write_data_h2c(", start)
function = source[start:end]
marker = "/* DS Link hardware lobby: transmit the test beacon at 1 Mbps. */"
if marker not in function:
    old = "pkt_info.ls = true;\n\n\treturn rtw_usb_write_data(rtwdev, &pkt_info, buf);"
    new = """pkt_info.ls = true;

	/* DS Link hardware lobby: transmit the test beacon at 1 Mbps. */
	if (size >= 36 && rtwdev->chip->id == RTW_CHIP_TYPE_8822B &&
	    rtwdev->hal.current_band_type == RTW_BAND_2G &&
	    buf[0] == 0x80 && buf[1] == 0 &&
	    ether_addr_equal_unaligned(buf + 10,
				      (const u8[]){ 0x00, 0x09, 0xbf, 0x11, 0x22, 0x33 }) &&
	    ether_addr_equal_unaligned(buf + 10, buf + 16)) {
		pkt_info.rate = DESC_RATE1M;
		pkt_info.rate_id = RTW_RATEID_B_20M;
		pkt_info.use_rate = true;
		pkt_info.dis_rate_fallback = true;
	}

	return rtw_usb_write_data(rtwdev, &pkt_info, buf);"""
    if function.count(old) != 1:
        raise SystemExit("The beacon descriptor function does not match the pinned LKL source")
    updated = source[:start] + function.replace(old, new, 1) + source[end:]
    driver.write_text(updated)
