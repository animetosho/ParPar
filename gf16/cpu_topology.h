#ifndef __GF16_CPU_TOPOLOGY_H__
#define __GF16_CPU_TOPOLOGY_H__

#include <stddef.h>
#include <stdint.h>
#include <vector>
#include <algorithm>
#include <string>

#if defined(_WINDOWS) || defined(__WINDOWS__) || defined(_WIN32) || defined(_WIN64)
# ifndef NOMINMAX
#  define NOMINMAX
# endif
# ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
# endif
# include <windows.h>
#elif defined(__linux) || defined(__linux__)
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <dirent.h>
# include <fcntl.h>
# include <unistd.h>
# include <sched.h>
#elif defined(__APPLE__) && defined(__MACH__)
# include <sys/types.h>
# include <sys/sysctl.h>
#endif

struct CpuCacheDomain {
	std::vector<int> cpus;
	size_t l2Size;
	size_t l3Size;
#if defined(_WINDOWS) || defined(__WINDOWS__) || defined(_WIN32) || defined(_WIN64)
	uint16_t group;
	uint64_t groupMask;
#endif
	CpuCacheDomain() : l2Size(0), l3Size(0)
#if defined(_WINDOWS) || defined(__WINDOWS__) || defined(_WIN32) || defined(_WIN64)
		, group(0), groupMask(0)
#endif
	{}
};

namespace gf16_cpu_topology_detail {

#if defined(__linux) || defined(__linux__)
static inline bool read_sysfs_line(const char* path, char* buf, size_t bufLen) {
	if(bufLen < 2) return false;
	int fd = open(path, O_RDONLY);
	if(fd < 0) return false;
	ssize_t n = read(fd, buf, bufLen - 1);
	close(fd);
	if(n <= 0) return false;
	buf[n] = '\0';
	// keep first line only and trim trailing whitespace
	char* nl = strchr(buf, '\n');
	if(nl) *nl = '\0';
	size_t len = strlen(buf);
	while(len > 0 && (buf[len-1] == '\r' || buf[len-1] == ' ' || buf[len-1] == '\t'))
		buf[--len] = '\0';
	return len > 0;
}

static inline size_t parse_cache_size_str(const char* s) {
	char* end = NULL;
	unsigned long long val = strtoull(s, &end, 10);
	if(end == s || val == 0) return 0;
	if(*end == 'K' || *end == 'k') val *= 1024ULL;
	else if(*end == 'M' || *end == 'm') val *= 1024ULL * 1024ULL;
	else if(*end == 'G' || *end == 'g') val *= 1024ULL * 1024ULL * 1024ULL;
	return (size_t)val;
}

static inline std::vector<int> parse_cpu_list(const char* s) {
	std::vector<int> cpus;
	const char* p = s;
	while(*p) {
		while(*p == ' ' || *p == ',' || *p == '\t') p++;
		if(!*p) break;
		char* end = NULL;
		long a = strtol(p, &end, 10);
		if(end == p || a < 0) break;
		p = end;
		long b = a;
		if(*p == '-') {
			p++;
			b = strtol(p, &end, 10);
			if(end == p || b < a) break;
			p = end;
		}
		for(long c = a; c <= b; c++)
			cpus.push_back((int)c);
	}
	std::sort(cpus.begin(), cpus.end());
	cpus.erase(std::unique(cpus.begin(), cpus.end()), cpus.end());
	return cpus;
}

static inline size_t count_cpu_list(const char* s) {
	size_t count = 0;
	const char* p = s;
	while(*p) {
		while(*p == ' ' || *p == ',' || *p == '\t') p++;
		if(!*p) break;
		char* end = NULL;
		long a = strtol(p, &end, 10);
		if(end == p || a < 0) break;
		p = end;
		long b = a;
		if(*p == '-') {
			p++;
			b = strtol(p, &end, 10);
			if(end == p || b < a) break;
			p = end;
		}
		count += (size_t)(b - a + 1);
	}
	return count;
}

static inline bool read_cpu_cache_info(int cpuId, size_t& l2Size, size_t& llcSize, std::vector<int>* llcSharedCpus) {
	l2Size = 0;
	llcSize = 0;
	if(llcSharedCpus) llcSharedCpus->clear();
	int bestLevel = 0;
	size_t l2SharedSize = 0;
	std::vector<int> l2SharedCpus;
	char path[160];
	char buf[256];
	for(int idx = 0; idx < 16; idx++) {
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpuId, idx);
		if(!read_sysfs_line(path, buf, sizeof(buf))) {
			if(idx == 0) return false;
			break;
		}
		int level = atoi(buf);
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%d/type", cpuId, idx);
		if(!read_sysfs_line(path, buf, sizeof(buf))) continue;
		if(strcmp(buf, "Instruction") == 0) continue;
		
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%d/size", cpuId, idx);
		if(!read_sysfs_line(path, buf, sizeof(buf))) continue;
		size_t sz = parse_cache_size_str(buf);
		if(!sz) continue;
		
		char sharedBuf[256];
		sharedBuf[0] = '\0';
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list", cpuId, idx);
		bool hasShared = read_sysfs_line(path, sharedBuf, sizeof(sharedBuf));
		
		if(level == 2) {
			size_t nShared = hasShared ? count_cpu_list(sharedBuf) : 0;
			if(nShared <= 2) {
				// Private per-core (or SMT-shared) L2
				l2Size = sz;
			} else if(sz >= 4 * 1024 * 1024) {
				// Cluster-shared large L2 (e.g. ARM/Apple-like big cluster without L3)
				l2SharedSize = sz;
				if(llcSharedCpus && hasShared) l2SharedCpus = parse_cpu_list(sharedBuf);
			}
		}
		if(level >= 3 && level >= bestLevel) {
			bestLevel = level;
			llcSize = sz;
			if(llcSharedCpus) {
				if(hasShared) *llcSharedCpus = parse_cpu_list(sharedBuf);
				else llcSharedCpus->clear();
			}
		}
	}
	if(llcSize == 0 && l2SharedSize > 0) {
		llcSize = l2SharedSize;
		if(llcSharedCpus) *llcSharedCpus = std::move(l2SharedCpus);
	}
	return (l2Size > 0 || llcSize > 0);
}

static inline int first_allowed_cpu() {
# if defined(CPU_ZERO) && defined(CPU_ISSET)
	cpu_set_t procMask;
	CPU_ZERO(&procMask);
	if(sched_getaffinity(0, sizeof(procMask), &procMask) == 0) {
		for(int c = 0; c < CPU_SETSIZE; c++) {
			if(CPU_ISSET(c, &procMask)) return c;
		}
	}
# endif
	return 0;
}
#endif

} // namespace gf16_cpu_topology_detail

static inline std::vector<CpuCacheDomain> detect_cpu_cache_domains() {
	std::vector<CpuCacheDomain> domains;
#if defined(__linux) || defined(__linux__)
	bool hasAffinity = false;
# if defined(CPU_ZERO) && defined(CPU_ISSET)
	cpu_set_t procMask;
	CPU_ZERO(&procMask);
	if(sched_getaffinity(0, sizeof(procMask), &procMask) == 0)
		hasAffinity = true;
# endif
	auto cpuAllowed = [&](int cpu) -> bool {
		if(cpu < 0) return false;
# if defined(CPU_ZERO) && defined(CPU_ISSET)
		if(hasAffinity) {
			if(cpu >= CPU_SETSIZE) return false;
			return CPU_ISSET(cpu, &procMask) != 0;
		}
# endif
		return true;
	};
	
	std::vector<int> onlineCpus;
	DIR* dir = opendir("/sys/devices/system/cpu");
	if(dir) {
		struct dirent* ent;
		while((ent = readdir(dir)) != NULL) {
			if(strncmp(ent->d_name, "cpu", 3) != 0) continue;
			const char* p = ent->d_name + 3;
			if(*p < '0' || *p > '9') continue;
			char* end = NULL;
			long id = strtol(p, &end, 10);
			if(*end != '\0' || id < 0) continue;
			if(cpuAllowed((int)id))
				onlineCpus.push_back((int)id);
		}
		closedir(dir);
	}
	std::sort(onlineCpus.begin(), onlineCpus.end());
	
	for(int cpu : onlineCpus) {
		size_t l2 = 0, l3 = 0;
		std::vector<int> shared;
		if(!gf16_cpu_topology_detail::read_cpu_cache_info(cpu, l2, l3, &shared))
			continue;
		if(!l3) continue;
		
		std::vector<int> filtered;
		for(int c : shared) {
			if(cpuAllowed(c)) filtered.push_back(c);
		}
		if(filtered.empty()) filtered.push_back(cpu);
		std::sort(filtered.begin(), filtered.end());
		filtered.erase(std::unique(filtered.begin(), filtered.end()), filtered.end());
		
		bool exists = false;
		for(auto& d : domains) {
			if(d.cpus == filtered) {
				if(!d.l2Size && l2) d.l2Size = l2;
				if(l3 > d.l3Size) d.l3Size = l3;
				exists = true;
				break;
			}
		}
		if(!exists) {
			CpuCacheDomain dom;
			dom.cpus = std::move(filtered);
			dom.l2Size = l2;
			dom.l3Size = l3;
			domains.push_back(std::move(dom));
		}
	}
	std::sort(domains.begin(), domains.end(), [](const CpuCacheDomain& a, const CpuCacheDomain& b) {
		if(a.cpus.empty() || b.cpus.empty()) return a.cpus.size() < b.cpus.size();
		return a.cpus.front() < b.cpus.front();
	});
#elif defined(_WINDOWS) || defined(__WINDOWS__) || defined(_WIN32) || defined(_WIN64)
	DWORD len = 0;
	GetLogicalProcessorInformationEx(RelationCache, NULL, &len);
	if(len > 0) {
		std::vector<uint8_t> buf(len);
		if(GetLogicalProcessorInformationEx(RelationCache, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
			size_t detectedL2 = 0;
			size_t offset = 0;
			while(offset < len) {
				auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + offset);
				if(info->Size == 0) break;
				if(info->Relationship == RelationCache && info->Cache.Type != CacheInstruction) {
					if(info->Cache.Level == 2 && info->Cache.CacheSize > 0) {
						detectedL2 = (size_t)info->Cache.CacheSize;
					} else if(info->Cache.Level == 3 && info->Cache.CacheSize > 0) {
						CpuCacheDomain dom;
						dom.l3Size = (size_t)info->Cache.CacheSize;
						dom.group = info->Cache.GroupMask.Group;
						dom.groupMask = (uint64_t)info->Cache.GroupMask.Mask;
						for(int bit = 0; bit < 64; bit++) {
							if(dom.groupMask & (1ULL << bit))
								dom.cpus.push_back(dom.group * 64 + bit);
						}
						if(!dom.cpus.empty())
							domains.push_back(std::move(dom));
					}
				}
				offset += info->Size;
			}
			for(auto& d : domains) {
				if(!d.l2Size) d.l2Size = detectedL2;
			}
		}
	}
#elif defined(__APPLE__) && defined(__MACH__)
	uint64_t l3 = 0, l2 = 0, perfL2 = 0;
	size_t sz = sizeof(l3);
	if(sysctlbyname("hw.l3cachesize", &l3, &sz, NULL, 0) != 0) l3 = 0;
	sz = sizeof(perfL2);
	if(sysctlbyname("hw.perflevel0.l2cachesize", &perfL2, &sz, NULL, 0) != 0) perfL2 = 0;
	sz = sizeof(l2);
	if(sysctlbyname("hw.l2cachesize", &l2, &sz, NULL, 0) != 0) l2 = 0;
	
	CpuCacheDomain dom;
	if(l3 > 0) {
		dom.l3Size = (size_t)l3;
		dom.l2Size = (size_t)(perfL2 ? perfL2 : l2);
	} else {
		// Apple Silicon has no L3; P-core cluster shares a large L2 (e.g. 12-16 MiB)
		uint64_t sharedL2 = perfL2 ? perfL2 : l2;
		if(sharedL2 >= 4ULL * 1024ULL * 1024ULL) {
			dom.l3Size = (size_t)sharedL2;
			dom.l2Size = 0;
		}
	}
	if(dom.l3Size > 0 || dom.l2Size > 0)
		domains.push_back(std::move(dom));
#endif
	return domains;
}

static inline void detect_cpu_cache_sizes(size_t& l2Size, size_t& l3Size, int cpuId = -1) {
	l2Size = 0;
	l3Size = 0;
#if defined(__linux) || defined(__linux__)
	if(cpuId < 0) {
		struct DefaultCacheSizes {
			size_t l2, l3;
			DefaultCacheSizes() : l2(0), l3(0) {
				int cpu = gf16_cpu_topology_detail::first_allowed_cpu();
				if(!gf16_cpu_topology_detail::read_cpu_cache_info(cpu, l2, l3, NULL) || (!l2 && !l3)) {
# ifdef _SC_LEVEL3_CACHE_SIZE
					long s3 = sysconf(_SC_LEVEL3_CACHE_SIZE);
					if(s3 > 0) l3 = (size_t)s3;
# endif
# ifdef _SC_LEVEL2_CACHE_SIZE
					long s2 = sysconf(_SC_LEVEL2_CACHE_SIZE);
					if(s2 > 0) l2 = (size_t)s2;
# endif
				}
			}
		};
		static const DefaultCacheSizes cached;
		l2Size = cached.l2;
		l3Size = cached.l3;
		return;
	}
	if(gf16_cpu_topology_detail::read_cpu_cache_info(cpuId, l2Size, l3Size, NULL) && (l2Size || l3Size))
		return;
#endif
	auto domains = detect_cpu_cache_domains();
	if(!domains.empty()) {
		if(cpuId >= 0) {
			for(const auto& d : domains) {
				if(std::find(d.cpus.begin(), d.cpus.end(), cpuId) != d.cpus.end()) {
					l2Size = d.l2Size;
					l3Size = d.l3Size;
					return;
				}
			}
		}
		l2Size = domains[0].l2Size;
		l3Size = domains[0].l3Size;
		return;
	}
#if defined(__linux) || defined(__linux__)
# ifdef _SC_LEVEL3_CACHE_SIZE
	long s3 = sysconf(_SC_LEVEL3_CACHE_SIZE);
	if(s3 > 0) l3Size = (size_t)s3;
# endif
# ifdef _SC_LEVEL2_CACHE_SIZE
	long s2 = sysconf(_SC_LEVEL2_CACHE_SIZE);
	if(s2 > 0) l2Size = (size_t)s2;
# endif
#endif
}

#endif // defined(__GF16_CPU_TOPOLOGY_H__)
