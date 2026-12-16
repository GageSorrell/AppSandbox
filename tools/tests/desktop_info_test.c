#include "../transport/asb_desktop_info.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    const uint64_t gib = UINT64_C(1073741824);
    AsbDesktopInfo info = {
        .gpu_pv = ASB_DESKTOP_GPU_ON,
        .ram_mb = 8192,
        .disk_used_bytes = 80 * gib,
        .disk_capacity_bytes = 64 * gib,
        .uptime_ms = 122000,
    };
    asb_desktop_info_text(info.vm_name, sizeof(info.vm_name), "Guest\r\n\tname \xC3\xA9");
    asb_desktop_info_text(info.gpu_model, sizeof(info.gpu_model), "Test GPU");
    asb_desktop_info_text(info.host_os, sizeof(info.host_os), "Windows 11");
    asb_desktop_info_text(info.host_version, sizeof(info.host_version), "25H2");
    asb_desktop_info_text(info.host_edition, sizeof(info.host_edition), "Pro");
    asb_desktop_info_text(info.host_arch, sizeof(info.host_arch), "ARM64");

    char line[ASB_DESKTOP_INFO_LINE_CAP], text[128], small[4];
    asb_desktop_info_text(small, sizeof(small), "ab\xC3\xA9");
    assert(!strcmp(small, "ab"));
    assert(!asb_desktop_info_encode(&info, small, sizeof(small)));
    assert(asb_desktop_info_encode(&info, line, sizeof(line)));
    assert(!strchr(line, '\r') && !strchr(line, '\n'));

    AsbDesktopInfoState guest = {0};
    assert(!asb_desktop_info_receive(&guest, line));
    assert(!guest.available);
    assert(asb_desktop_info_receive(&guest, ASB_DESKTOP_INFO_ENABLED));
    assert(!guest.available && guest.enabled);
    assert(asb_desktop_info_receive(&guest, line));
    assert(guest.available && guest.info.gpu_pv == ASB_DESKTOP_GPU_ON);
    assert(!strcmp(guest.info.vm_name, "Guest   name \xC3\xA9"));
    assert(!strcmp(guest.info.gpu_model, "Test GPU"));
    assert(!strcmp(guest.info.host_os, "Windows 11"));
    assert(!strcmp(guest.info.host_version, "25H2"));
    assert(!strcmp(guest.info.host_edition, "Pro"));
    assert(!strcmp(guest.info.host_arch, "ARM64"));
    assert(guest.info.ram_mb == 8192 && guest.info.uptime_ms == 122000);
    assert(asb_desktop_info_format_storage(&guest.info, text, sizeof(text)));
    assert(!strcmp(text, "Storage: 80.0 GiB / 64.0 GiB (125.0%)"));

    assert(!asb_desktop_info_receive(&guest, "desktop_info:2:unused"));
    assert(!asb_desktop_info_receive(&guest, "desktop_info:1:truncated"));
    assert(!asb_desktop_info_receive(&guest, ASB_DESKTOP_INFO_PREFIX "a\tb\tc\td\te\tf\t3\t1\t2\t3\t4"));
    assert(!asb_desktop_info_receive(&guest, ASB_DESKTOP_INFO_PREFIX "a\tb\tc\td\te\tf\t1\t1\t-2\t3\t4"));
    assert(!asb_desktop_info_receive(&guest, ASB_DESKTOP_INFO_PREFIX "a\tb\tc\td\te\tf\t1\t1\t2\t3\t18446744073709551616"));
    assert(guest.available && guest.info.uptime_ms == 122000);
    assert(asb_desktop_info_receive(&guest, ASB_DESKTOP_INFO_DISABLED));
    assert(!guest.enabled && !guest.available && !guest.info.vm_name[0]);
    assert(!asb_desktop_info_receive(&guest, line));

    info.gpu_pv = ASB_DESKTOP_GPU_OFF;
    info.disk_used_bytes = ASB_DESKTOP_INFO_UNAVAILABLE;
    info.uptime_ms = ASB_DESKTOP_INFO_UNAVAILABLE;
    assert(asb_desktop_info_encode(&info, line, sizeof(line)));
    assert(asb_desktop_info_receive(&guest, ASB_DESKTOP_INFO_ENABLED));
    assert(asb_desktop_info_receive(&guest, line));
    assert(guest.info.uptime_ms == ASB_DESKTOP_INFO_UNAVAILABLE);
    assert(asb_desktop_info_format_storage(&guest.info, text, sizeof(text)));
    assert(!strcmp(text, "Storage: unavailable / 64.0 GiB"));

    assert(asb_desktop_info_refresh_delay(0) == 60000);
    assert(asb_desktop_info_refresh_delay(60001) == 59999);
    assert(asb_desktop_info_refresh_delay(3599999) == 1);
    assert(asb_desktop_info_refresh_delay(3600000) == 3600000);
    assert(asb_desktop_info_refresh_delay(3659999) == 3540001);
    assert(asb_desktop_info_refresh_delay(7200000) == 3600000);
    assert(asb_desktop_info_refresh_delay(ASB_DESKTOP_INFO_UNAVAILABLE) == 60000);
    puts("PASS desktop information codec, disabled state, storage formatting and refresh boundaries");
    return 0;
}
