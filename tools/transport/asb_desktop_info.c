#include "asb_desktop_info.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

void asb_desktop_info_text(char *out, size_t cap, const char *text)
{
    if (!cap) return;
    size_t len = text ? strlen(text) : 0;
    if (len >= cap) {
        len = cap - 1;
        while (len && ((unsigned char)text[len] & 0xc0) == 0x80) --len;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)text[i];
        out[i] = c < 32 || c == 127 ? ' ' : text[i];
    }
    out[len] = '\0';
}

int asb_desktop_info_encode(const AsbDesktopInfo *info, char *line, size_t cap)
{
    int n = snprintf(line, cap, ASB_DESKTOP_INFO_PREFIX
        "%s\t%s\t%s\t%s\t%s\t%s\t%d\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64,
        info->vm_name, info->gpu_model, info->host_os, info->host_version,
        info->host_edition, info->host_arch, (int)info->gpu_pv, info->ram_mb,
        info->disk_used_bytes, info->disk_capacity_bytes, info->uptime_ms);
    return n > 0 && (size_t)n < cap;
}

static int read_text(const char **line, char *out, size_t cap)
{
    const char *end = strchr(*line, '\t');
    if (!end || (size_t)(end - *line) >= cap) return 0;
    for (const char *c = *line; c < end; ++c)
        if ((unsigned char)*c < 32 || *c == 127) return 0;
    memcpy(out, *line, (size_t)(end - *line));
    out[end - *line] = '\0';
    *line = end + 1;
    return 1;
}

static int read_number(const char **line, uint64_t *out, char terminator)
{
    const char *c = *line;
    uint64_t n = 0;
    if (*c < '0' || *c > '9') return 0;
    while (*c >= '0' && *c <= '9') {
        unsigned digit = (unsigned)(*c++ - '0');
        if (n > (UINT64_MAX - digit) / 10) return 0;
        n = n * 10 + digit;
    }
    if (*c != terminator) return 0;
    *line = terminator ? c + 1 : c;
    *out = n;
    return 1;
}

int asb_desktop_info_receive(AsbDesktopInfoState *state, const char *line)
{
    if (!strcmp(line, ASB_DESKTOP_INFO_DISABLED)) {
        memset(state, 0, sizeof(*state));
        return 1;
    }
    if (!strcmp(line, ASB_DESKTOP_INFO_ENABLED)) {
        state->enabled = 1;
        return 1;
    }
    if (!state->enabled ||
        strncmp(line, ASB_DESKTOP_INFO_PREFIX, sizeof(ASB_DESKTOP_INFO_PREFIX) - 1))
        return 0;
    line += sizeof(ASB_DESKTOP_INFO_PREFIX) - 1;

    AsbDesktopInfo info = {0};
    uint64_t gpu;
    if (!read_text(&line, info.vm_name, sizeof(info.vm_name)) ||
        !read_text(&line, info.gpu_model, sizeof(info.gpu_model)) ||
        !read_text(&line, info.host_os, sizeof(info.host_os)) ||
        !read_text(&line, info.host_version, sizeof(info.host_version)) ||
        !read_text(&line, info.host_edition, sizeof(info.host_edition)) ||
        !read_text(&line, info.host_arch, sizeof(info.host_arch)) ||
        !read_number(&line, &gpu, '\t') || gpu > ASB_DESKTOP_GPU_ON ||
        !read_number(&line, &info.ram_mb, '\t') ||
        !read_number(&line, &info.disk_used_bytes, '\t') ||
        !read_number(&line, &info.disk_capacity_bytes, '\t') ||
        !read_number(&line, &info.uptime_ms, '\0'))
        return 0;

    info.gpu_pv = (AsbDesktopGpu)gpu;
    state->info = info;
    state->available = 1;
    return 1;
}

uint64_t asb_desktop_info_refresh_delay(uint64_t uptime_ms)
{
    const uint64_t minute = 60000, hour = 3600000;
    if (uptime_ms == ASB_DESKTOP_INFO_UNAVAILABLE) return minute;
    uint64_t interval = uptime_ms < hour ? minute : hour;
    return interval - uptime_ms % interval;
}

int asb_desktop_info_format_storage(const AsbDesktopInfo *info, char *text, size_t cap)
{
    const double gib = 1073741824.0;
    int n;
    if (!info->disk_capacity_bytes || info->disk_capacity_bytes == ASB_DESKTOP_INFO_UNAVAILABLE)
        n = snprintf(text, cap, "Storage: unavailable");
    else if (info->disk_used_bytes == ASB_DESKTOP_INFO_UNAVAILABLE)
        n = snprintf(text, cap, "Storage: unavailable / %.1f GiB", info->disk_capacity_bytes / gib);
    else
        n = snprintf(text, cap, "Storage: %.1f GiB / %.1f GiB (%.1f%%)",
            info->disk_used_bytes / gib, info->disk_capacity_bytes / gib,
            100.0 * (double)info->disk_used_bytes / (double)info->disk_capacity_bytes);
    return n >= 0 && (size_t)n < cap;
}
