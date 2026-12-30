#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "waydisplay/wd_linux.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_log.h"
#include <linux/sockios.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

unsigned wd_linux_worker_count(unsigned cores, unsigned quota, unsigned reserved, unsigned maximum) {
    if (quota && cores > quota)
        cores = quota;
    return cores <= reserved ? 1 : (cores - reserved < maximum ? cores - reserved : maximum);
}
static pthread_once_t init = PTHREAD_ONCE_INIT;
static unsigned       cores, quota;
static int            cpus[CPU_SETSIZE];
static bool           place;

static int topology(int cpu, const char* key) {
    char path[192];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/%s", cpu, key);
    FILE* f = fopen(path, "re");
    int   v = -1;
    if (f)
    {
        if (fscanf(f, "%d", &v) != 1)
            v = -1;
        fclose(f);
    }
    return v;
}
static void read_quota(const char* base) {
    char path[4096];
    if (snprintf(path, sizeof(path), "%s/cpu.max", base) >= (int)sizeof(path))
        return;
    FILE* f = fopen(path, "re");
    if (!f)
        return;
    unsigned long long us, period;
    if (fscanf(f, "%llu %llu", &us, &period) == 2 && us && period)
    {
        unsigned long long count = us / period + (us % period != 0);
        if (count <= CPU_SETSIZE && (!quota || count < quota))
            quota = (unsigned)count;
    }
    fclose(f);
}
static void detect(void) {
    const char* option = getenv("WAYDISPLAY_CPU_PLACEMENT");
    place              = option && strcmp(option, "1") == 0;
    cpu_set_t allowed;
    int       packages[CPU_SETSIZE], physical[CPU_SETSIZE];
    if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0)
    {
        for (int cpu = 0; cpu < CPU_SETSIZE; cpu++)
        {
            if (!CPU_ISSET(cpu, &allowed))
                continue;
            int      socket = topology(cpu, "physical_package_id"), core = topology(cpu, "core_id");
            unsigned i = 0;
            if (core >= 0 && socket >= 0)
                while (i < cores && (packages[i] != socket || physical[i] != core))
                    ++i;
            if (core >= 0 && socket >= 0 && i < cores)
                continue;
            physical[cores] = core;
            packages[cores] = socket;
            cpus[cores++]   = cpu;
        }
    }
    if (!cores)
    {
        cores = 1;
        place = false;
    }
    read_quota("/sys/fs/cgroup");
    FILE* f = fopen("/proc/self/cgroup", "re");
    if (f)
    {
        char line[4096], path[4096];
        while (fgets(line, sizeof(line), f))
        {
            if (strncmp(line, "0::/", 4) || strstr(line, ".."))
                continue;
            line[strcspn(line, "\n")] = 0;
            if (snprintf(path, sizeof(path), "/sys/fs/cgroup%s", line + 3) >= (int)sizeof(path))
                break;
            for (char* end = strrchr(path, '/'); end && end >= path + 14; end = strrchr(path, '/'))
            {
                read_quota(path);
                *end = 0;
            }
        }
        fclose(f);
    }
}
unsigned wd_linux_encoder_count(void) {
    pthread_once(&init, detect);
    return wd_linux_worker_count(cores, quota, place && cores >= 3 ? 2u : WD_STREAM_ENCODER_RESERVED_CPUS, WD_STREAM_ENCODER_MAX_THREADS);
}
void wd_linux_thread(enum wd_cpu_role role, unsigned index, const char* name) {
    pthread_once(&init, detect);
    (void)pthread_setname_np(pthread_self(), name);
    // Preserve the main thread's affinity so spawned applications inherit the user's CPU mask.
    if (!place || cores < 3 || role == WD_CPU_DISPLAY)
        return;
    unsigned  slot = role == WD_CPU_NETWORK ? 1u : role == WD_CPU_BACKGROUND ? 0u : 2u + index % (cores - 2);
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpus[slot], &mask);
    int rc = pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask);
    if (rc)
        WD_LOG_WARN("CPU placement for %s failed: %s", name, strerror(rc));
}

bool wd_linux_tcp_full(uint64_t pending, uint64_t unsent, uint64_t packet, uint64_t limit) {
    return pending > limit || unsent > limit - pending || packet > limit - pending - unsent;
}
void wd_linux_tcp_sample(struct wd_tcp_pressure* p, int fd, uint64_t limit, uint64_t now_ns) {
    if (fd < 0)
        return;
    if (p->sampled_ns && p->fd == fd && now_ns - p->sampled_ns < 2000000ull)
        return;
    int n     = 0;
    p->unsent = ioctl(fd, SIOCOUTQNSD, &n) == 0 && n > 0 ? (uint32_t)n : 0;
    if (!p->sampled_ns || fd != p->fd || p->sampled_ns / 1000000000ull != now_ns / 1000000000ull)
    {
        struct tcp_info info = {0};
        socklen_t       len  = sizeof(info);
        if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len) == 0)
        {
            p->rtt_us      = info.tcpi_rtt;
            p->retransmits = info.tcpi_total_retrans;
        }
#ifdef TCP_NOTSENT_LOWAT
        // Limit unsent data only. The congestion window must still cover the full RTT.
        uint32_t lowat = (uint32_t)(limit / 2);
        if (setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat)) == 0)
            p->lowat = lowat;
#endif
        WD_LOG_STATS("tcp-queue: unsent=%u rtt_us=%u retransmits=%u lowat=%u limit=%llu", p->unsent, p->rtt_us, p->retransmits, p->lowat,
                     (unsigned long long)limit);
    }
    p->fd         = fd;
    p->sampled_ns = now_ns;
}
