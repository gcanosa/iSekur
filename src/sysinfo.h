// What isekur.sysinfo() reports about this machine (sysinfo.cpp). Only std types: core.h clashes with macOS's headers.
#pragma once
#include <string>

struct SysInfo {
    std::string host, os, kernel, arch, distro, cpu;  // distro: "Debian GNU/Linux 12", "macOS 15.1"; empty when unknown
    int cores = 0;
    long uptime = -1;                                 // seconds, -1 unknown
    double load[3] = {-1, -1, -1};
    unsigned long long disk_total = 0, disk_free = 0;  // the disk the home folder is on (macOS: the data volume)
};

SysInfo sys_info();
bool mem_free(unsigned long long& avail, unsigned long long& total);
int battery_pct();
