// What /statusbar and isekur.sysinfo() show about this machine: CPU, memory, battery, uptime, disk. Kept out of
// core.h's way: macOS's headers define their own Style.
#include "sysinfo.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sys/param.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <unistd.h>
#if defined(__linux__) || defined(__CYGWIN__)
#define SI_PROC 1  // /proc/meminfo, /proc/uptime, /proc/cpuinfo
#else
#include <sys/sysctl.h>  // glibc 2.32+, musl and Cygwin don't have it
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#endif

long long now_ms();

// cpu ticks (busy, total) since boot; false if the system won't say
static bool cpu_ticks(unsigned long long& busy, unsigned long long& total) {
#ifdef __APPLE__
    host_cpu_load_info_data_t d;
    mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&d, &n) != KERN_SUCCESS) return false;
    unsigned long long idle = d.cpu_ticks[CPU_STATE_IDLE];
    total = idle + d.cpu_ticks[CPU_STATE_USER] + d.cpu_ticks[CPU_STATE_SYSTEM] + d.cpu_ticks[CPU_STATE_NICE];
#else
    FILE* f = fopen("/proc/stat", "r");
    if (!f) return false;
    unsigned long long v[8] = {};
    int got = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    fclose(f);
    if (got < 4) return false;
    unsigned long long idle = v[3] + v[4];  // idle + iowait
    total = 0;
    for (auto x : v) total += x;
#endif
    busy = total - idle;
    return true;
}

// CPU use since the previous call at least a second ago, -1 until there are two samples
int cpu_pct() {
    static unsigned long long pb, pt;
    static long long at;
    static int last = -1;
    long long now = now_ms();
    if (at && now - at < 1000) return last;
    unsigned long long b, t;
    if (!cpu_ticks(b, t)) return -1;
    if (at && t > pt) last = (int)((b - pb) * 100 / (t - pt));
    pb = b, pt = t, at = now;
    return last;
}

// bytes free (available to programs) and total; read at most once a second (every frame draws it)
static bool mem_read(unsigned long long& avail, unsigned long long& total);
bool mem_free(unsigned long long& avail, unsigned long long& total) {
    static unsigned long long a, t;
    static long long at;
    static bool ok;
    long long now = now_ms();
    if (!at || now - at >= 1000) ok = mem_read(a, t), at = now;
    avail = a, total = t;
    return ok;
}

static bool mem_read(unsigned long long& avail, unsigned long long& total) {
#ifdef __APPLE__
    size_t len = sizeof total;
    if (sysctlbyname("hw.memsize", &total, &len, nullptr, 0)) return false;
    vm_statistics64_data_t vm;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm, &n) != KERN_SUCCESS) return false;
    // ponytail: free + inactive + speculative, close to what Activity Monitor calls not used
    avail = (unsigned long long)(vm.free_count + vm.inactive_count + vm.speculative_count) * (unsigned long long)vm_kernel_page_size;
    return true;
#else
    FILE* f = fopen("/proc/meminfo", "r");
    if (!f) return false;
    char k[64];
    unsigned long long v, mt = 0, ma = 0, mf = 0;
    while (fscanf(f, "%63s %llu kB", k, &v) == 2) {
        if (!strcmp(k, "MemTotal:")) mt = v;
        else if (!strcmp(k, "MemAvailable:")) ma = v;
        else if (!strcmp(k, "MemFree:")) mf = v;
    }
    fclose(f);
    total = mt * 1024, avail = (ma ? ma : mf) * 1024;  // no MemAvailable before Linux 3.14
    return mt > 0;
#endif
}

// battery charge 0-100, -1 without a battery (a desktop, a server); asked every 30s, it moves slowly
// and on macOS each ask is a trip to the power daemon
static int battery_read();
int battery_pct() {
    static int last = -1;
    static long long at;
    long long now = now_ms();
    if (!at || now - at >= 30000) last = battery_read(), at = now;
    return last;
}

static int battery_read() {
#ifdef __APPLE__
    int pct = -1;
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return -1;
    CFArrayRef list = IOPSCopyPowerSourcesList(info);
    for (CFIndex i = 0; list && i < CFArrayGetCount(list) && pct < 0; i++) {
        CFDictionaryRef d = IOPSGetPowerSourceDescription(info, CFArrayGetValueAtIndex(list, i));
        CFStringRef type = d ? (CFStringRef)CFDictionaryGetValue(d, CFSTR(kIOPSTypeKey)) : nullptr;
        if (!type || CFStringCompare(type, CFSTR(kIOPSInternalBatteryType), 0) != kCFCompareEqualTo) continue;
        int cur = 0, max = 0;
        auto num = [&](CFStringRef k, int& out) {
            CFNumberRef n = (CFNumberRef)CFDictionaryGetValue(d, k);
            return n && CFNumberGetValue(n, kCFNumberIntType, &out);
        };
        if (num(CFSTR(kIOPSCurrentCapacityKey), cur) && num(CFSTR(kIOPSMaxCapacityKey), max) && max > 0) pct = cur * 100 / max;
    }
    if (list) CFRelease(list);
    CFRelease(info);
    return pct;
#else
    for (const char* f : {"/sys/class/power_supply/BAT0/capacity", "/sys/class/power_supply/BAT1/capacity"}) {
        FILE* fp = fopen(f, "r");
        if (!fp) continue;
        int v = -1;
        if (fscanf(fp, "%d", &v) != 1) v = -1;
        fclose(fp);
        if (v >= 0) return std::min(v, 100);
    }
    return -1;
#endif
}

// ---- isekur.sysinfo(): the facts that don't move every second -------------------------

#ifdef SI_PROC
// the value of "key" in a "key : value" or KEY="value" file; empty when it isn't there
static std::string file_value(const char* path, const std::string& key, char sep) {
    std::ifstream f(path);
    for (std::string l; std::getline(f, l);) {
        size_t c = l.find(sep);
        if (c == std::string::npos) continue;
        std::string k = l.substr(0, c);
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
        if (k != key) continue;
        std::string v = l.substr(c + 1);
        v.erase(0, v.find_first_not_of(" \t\""));
        while (!v.empty() && (v.back() == '"' || v.back() == ' ')) v.pop_back();
        return v;
    }
    return "";
}
#endif

SysInfo sys_info() {
    SysInfo s;
    char h[256] = "";
    if (gethostname(h, sizeof h - 1) == 0) s.host = std::string(h).substr(0, std::string(h).find('.'));
    struct utsname u;
    if (uname(&u) == 0) s.os = u.sysname, s.kernel = u.release, s.arch = u.machine;
    s.cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
    getloadavg(s.load, 3);
    struct statvfs sv;
#ifdef __APPLE__
    const char* disk = "/System/Volumes/Data";  // "/" is the sealed system volume: its size is not what you have to use
    if (statvfs(disk, &sv) != 0) disk = "/";
#else
    const char* disk = "/";
#endif
    if (statvfs(disk, &sv) == 0) s.disk_total = (unsigned long long)sv.f_blocks * sv.f_frsize, s.disk_free = (unsigned long long)sv.f_bavail * sv.f_frsize;
#ifdef SI_PROC
    if (std::ifstream f("/proc/uptime"); f) {
        double up;
        if (f >> up) s.uptime = (long)up;
    }
    s.distro = file_value("/etc/os-release", "PRETTY_NAME", '=');
    for (const char* k : {"model name", "Hardware", "Model", "cpu model"})
        if (s.cpu.empty()) s.cpu = file_value("/proc/cpuinfo", k, ':');
#else
    struct timeval bt;
    size_t len = sizeof bt;
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (sysctl(mib, 2, &bt, &len, nullptr, 0) == 0 && bt.tv_sec) s.uptime = (long)(time(nullptr) - bt.tv_sec);
#ifdef __APPLE__
    char buf[256];
    len = sizeof buf;
    if (sysctlbyname("machdep.cpu.brand_string", buf, &len, nullptr, 0) == 0) s.cpu = buf;
    len = sizeof buf;
    if (sysctlbyname("kern.osproductversion", buf, &len, nullptr, 0) == 0) s.distro = std::string("macOS ") + buf;
#else
    char buf[256];
    len = sizeof buf;
    int hw[2] = {CTL_HW, HW_MODEL};
    if (sysctl(hw, 2, buf, &len, nullptr, 0) == 0) s.cpu = buf;
#endif
#endif
    return s;
}
