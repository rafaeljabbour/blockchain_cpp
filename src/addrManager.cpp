#include "addrManager.h"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <random>

#include "config.h"
#include "crypto.h"
#include "serialization.h"

std::string AddrManager::MakeKey(const NetAddr& addr) {
    return ExtractIPv4(addr) + ":" + std::to_string(addr.port);
}

std::string AddrManager::ExtractIPv4(const NetAddr& addr) {
    // NetAddr stores IPv4 as IPv4-mapped IPv6: [10 zeros][0xFF][0xFF][4 IPv4 bytes]
    return std::to_string(addr.ip[12]) + "." + std::to_string(addr.ip[13]) + "." +
           std::to_string(addr.ip[14]) + "." + std::to_string(addr.ip[15]);
}

std::string AddrManager::GetGroup(const NetAddr& addr) {
    // /16 group: first two octets of the IPv4 address
    return std::to_string(addr.ip[12]) + "." + std::to_string(addr.ip[13]);
}

size_t AddrManager::GetNewBucket(const NetAddr& addr, const std::string& source) {
    // bucket = hash(source_group, addr_group) % ADDRMAN_NEW_BUCKET_COUNT
    // this ensures a single source can only place addresses into a limited set of buckets
    std::string addrGroup = GetGroup(addr);

    // extract source group from "ip:port" string
    std::string sourceGroup;
    auto colonPos = source.find(':');
    if (colonPos != std::string::npos) {
        std::string sourceIP = source.substr(0, colonPos);
        // get /16 group from source IP
        auto firstDot = sourceIP.find('.');
        auto secondDot = sourceIP.find('.', firstDot + 1);
        if (firstDot != std::string::npos && secondDot != std::string::npos) {
            sourceGroup = sourceIP.substr(0, secondDot);
        } else {
            sourceGroup = sourceIP;
        }
    } else {
        sourceGroup = source;
    }

    std::string hashInput = sourceGroup + ":" + addrGroup;
    std::vector<uint8_t> hash =
        SHA256Hash(std::vector<uint8_t>(hashInput.begin(), hashInput.end()));

    // use first 4 bytes as bucket index
    uint32_t h = ReadUint32(hash, 0);
    return static_cast<size_t>(h % ADDRMAN_NEW_BUCKET_COUNT);
}

size_t AddrManager::GetTriedBucket(const NetAddr& addr) {
    // bucket = hash(addr_group) % ADDRMAN_TRIED_BUCKET_COUNT
    std::string addrGroup = GetGroup(addr);
    std::vector<uint8_t> hash =
        SHA256Hash(std::vector<uint8_t>(addrGroup.begin(), addrGroup.end()));

    uint32_t h = ReadUint32(hash, 0);
    return static_cast<size_t>(h % ADDRMAN_TRIED_BUCKET_COUNT);
}

void AddrManager::AddToNewBucket(const std::string& key, size_t bucket) {
    auto& bkt = newBuckets[bucket];

    // already in this bucket
    if (std::find(bkt.begin(), bkt.end(), key) != bkt.end()) return;

    if (bkt.size() < ADDRMAN_BUCKET_SIZE) {
        bkt.push_back(key);
        return;
    }

    // bucket is full: evict a random entry
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<size_t> dist(0, bkt.size() - 1);
    size_t evictIdx = dist(gen);

    std::string evictKey = bkt[evictIdx];

    // remove the evicted entry from the bucket
    bkt[evictIdx] = bkt.back();
    bkt.pop_back();

    // check if the evicted entry exists in any other new bucket
    bool inOtherBucket = false;
    for (size_t i = 0; i < ADDRMAN_NEW_BUCKET_COUNT; i++) {
        if (i == bucket) continue;
        if (std::find(newBuckets[i].begin(), newBuckets[i].end(), evictKey) !=
            newBuckets[i].end()) {
            inOtherBucket = true;
            break;
        }
    }

    // if not in any other bucket and not tried, remove from mapAddr
    if (!inOtherBucket) {
        auto it = mapAddr.find(evictKey);
        if (it != mapAddr.end() && !it->second.isTried) {
            mapAddr.erase(it);
        }
    }

    bkt.push_back(key);
}

void AddrManager::MoveToTried(const std::string& key) {
    auto it = mapAddr.find(key);
    if (it == mapAddr.end()) return;

    AddrInfo& info = it->second;

    // remove from all new buckets
    for (auto& bkt : newBuckets) {
        bkt.erase(std::remove(bkt.begin(), bkt.end(), key), bkt.end());
    }

    info.isTried = true;

    size_t bucket = GetTriedBucket(info.addr);
    auto& triedBkt = triedBuckets[bucket];

    // already in tried bucket
    if (std::find(triedBkt.begin(), triedBkt.end(), key) != triedBkt.end()) return;

    if (triedBkt.size() < ADDRMAN_BUCKET_SIZE) {
        triedBkt.push_back(key);
        return;
    }

    // tried bucket full: evict oldest entry back to new table
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<size_t> dist(0, triedBkt.size() - 1);
    size_t evictIdx = dist(gen);

    std::string evictKey = triedBkt[evictIdx];
    triedBkt[evictIdx] = triedBkt.back();
    triedBkt.pop_back();

    // move evicted entry back to new table
    auto evictIt = mapAddr.find(evictKey);
    if (evictIt != mapAddr.end()) {
        evictIt->second.isTried = false;
        size_t newBucket = GetNewBucket(evictIt->second.addr, evictIt->second.source);
        AddToNewBucket(evictKey, newBucket);
    }

    triedBkt.push_back(key);
}

void AddrManager::SetSelfAddr(const std::string& ip, uint16_t port) {
    std::lock_guard<std::mutex> lock(mtx);
    selfAddr = ip + ":" + std::to_string(port);
}

void AddrManager::Add(const NetAddr& addr, const std::string& source) {
    std::lock_guard<std::mutex> lock(mtx);

    std::string key = MakeKey(addr);

    if (key == selfAddr) return;
    if (addr.port == 0) return;

    // don't add anything in the future from clock skew
    uint32_t now = static_cast<uint32_t>(std::time(nullptr));
    if (addr.time > now + 600) return;

    auto it = mapAddr.find(key);
    if (it != mapAddr.end()) {
        // update timestamp if newer
        if (addr.time > it->second.addr.time) {
            it->second.addr.time = addr.time;
        }
        return;
    }

    // new entry
    AddrInfo info;
    info.addr = addr;
    info.source = source;
    mapAddr[key] = info;

    size_t bucket = GetNewBucket(addr, source);
    AddToNewBucket(key, bucket);
}

void AddrManager::AddMultiple(const std::vector<NetAddr>& addrs, const std::string& source) {
    std::lock_guard<std::mutex> lock(mtx);

    uint32_t now = static_cast<uint32_t>(std::time(nullptr));

    for (const auto& addr : addrs) {
        std::string key = MakeKey(addr);

        if (key == selfAddr) continue;
        if (addr.port == 0) continue;
        if (addr.time > now + 600) continue;

        auto it = mapAddr.find(key);
        if (it != mapAddr.end()) {
            if (addr.time > it->second.addr.time) {
                it->second.addr.time = addr.time;
            }
            continue;
        }

        AddrInfo info;
        info.addr = addr;
        info.source = source;
        mapAddr[key] = info;

        size_t bucket = GetNewBucket(addr, source);
        AddToNewBucket(key, bucket);
    }
}

void AddrManager::MarkGood(const std::string& ip, uint16_t port) {
    std::lock_guard<std::mutex> lock(mtx);

    std::string key = ip + ":" + std::to_string(port);
    auto it = mapAddr.find(key);
    if (it == mapAddr.end()) return;

    it->second.addr.time = static_cast<uint32_t>(std::time(nullptr));
    it->second.attempts = 0;

    if (!it->second.isTried) {
        MoveToTried(key);
    }
}

void AddrManager::Remove(const std::string& ip, uint16_t port) {
    std::lock_guard<std::mutex> lock(mtx);

    std::string key = ip + ":" + std::to_string(port);
    auto it = mapAddr.find(key);
    if (it == mapAddr.end()) return;

    // remove from bucket tables
    if (it->second.isTried) {
        for (auto& bkt : triedBuckets) {
            bkt.erase(std::remove(bkt.begin(), bkt.end(), key), bkt.end());
        }
    } else {
        for (auto& bkt : newBuckets) {
            bkt.erase(std::remove(bkt.begin(), bkt.end(), key), bkt.end());
        }
    }

    mapAddr.erase(it);
}

std::vector<NetAddr> AddrManager::GetRandomAddresses(
    size_t count, const std::vector<std::string>& excludeAddrs) const {
    std::lock_guard<std::mutex> lock(mtx);

    uint32_t now = static_cast<uint32_t>(std::time(nullptr));

    // prefer tried addresses, then fall back to new
    std::vector<const NetAddr*> candidates;
    candidates.reserve(mapAddr.size());

    for (const auto& [key, info] : mapAddr) {
        if (now - info.addr.time > ADDR_MAX_AGE_SECS) continue;

        bool excluded = false;
        for (const auto& ex : excludeAddrs) {
            if (key == ex) {
                excluded = true;
                break;
            }
        }
        if (excluded) continue;

        candidates.push_back(&info.addr);
    }

    // shuffle and take up to count
    std::vector<size_t> indices(candidates.size());
    std::iota(indices.begin(), indices.end(), 0);

    std::random_device rd;
    std::mt19937 gen(rd());
    std::shuffle(indices.begin(), indices.end(), gen);

    std::vector<NetAddr> result;
    size_t resultCount = std::min(count, candidates.size());
    result.reserve(resultCount);

    for (size_t i = 0; i < resultCount; i++) {
        result.push_back(*candidates[indices[i]]);
    }

    return result;
}

std::vector<NetAddr> AddrManager::GetAddressesForGossip() const {
    std::lock_guard<std::mutex> lock(mtx);

    uint32_t now = static_cast<uint32_t>(std::time(nullptr));

    std::vector<const NetAddr*> candidates;
    candidates.reserve(mapAddr.size());

    for (const auto& [key, info] : mapAddr) {
        if (now - info.addr.time <= ADDR_MAX_AGE_SECS) {
            candidates.push_back(&info.addr);
        }
    }

    std::vector<size_t> indices(candidates.size());
    std::iota(indices.begin(), indices.end(), 0);

    std::random_device rd;
    std::mt19937 gen(rd());
    std::shuffle(indices.begin(), indices.end(), gen);

    std::vector<NetAddr> result;
    size_t resultCount = std::min(ADDR_GETADDR_MAX, candidates.size());
    result.reserve(resultCount);

    for (size_t i = 0; i < resultCount; i++) {
        result.push_back(*candidates[indices[i]]);
    }

    return result;
}

size_t AddrManager::Size() const {
    std::lock_guard<std::mutex> lock(mtx);
    return mapAddr.size();
}

size_t AddrManager::NewSize() const {
    std::lock_guard<std::mutex> lock(mtx);
    size_t count = 0;
    for (const auto& [key, info] : mapAddr) {
        if (!info.isTried) count++;
    }
    return count;
}

size_t AddrManager::TriedSize() const {
    std::lock_guard<std::mutex> lock(mtx);
    size_t count = 0;
    for (const auto& [key, info] : mapAddr) {
        if (info.isTried) count++;
    }
    return count;
}

bool AddrManager::Contains(const std::string& ip, uint16_t port) const {
    std::lock_guard<std::mutex> lock(mtx);
    return mapAddr.count(ip + ":" + std::to_string(port)) > 0;
}

// file format: [count(4)] [isTried(1) source_len(4) source_bytes NetAddr_serialized] ...
void AddrManager::SaveToFile() const {
    std::lock_guard<std::mutex> lock(mtx);

    std::string path = Config::GetPeersPath();
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());

    std::vector<uint8_t> data;
    WriteUint32(data, static_cast<uint32_t>(mapAddr.size()));

    for (const auto& [key, info] : mapAddr) {
        // isTried flag
        data.push_back(info.isTried ? 1 : 0);

        // source string
        WriteUint32(data, static_cast<uint32_t>(info.source.size()));
        data.insert(data.end(), info.source.begin(), info.source.end());

        // NetAddr with timestamp
        std::vector<uint8_t> serialized = info.addr.Serialize(/*includeTime=*/true);
        data.insert(data.end(), serialized.begin(), serialized.end());
    }

    std::ofstream out(path, std::ios::binary);
    if (!out) {
        std::cerr << "[addrmanager] Failed to open " << path << " for writing" << std::endl;
        return;
    }

    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    size_t triedCount = 0;
    for (const auto& [k, v] : mapAddr) {
        if (v.isTried) triedCount++;
    }
    std::cout << "[addrmanager] Saved " << mapAddr.size() << " addresses (" << triedCount
              << " tried) to " << path << std::endl;
}

void AddrManager::LoadFromFile() {
    std::lock_guard<std::mutex> lock(mtx);

    std::string path = Config::GetPeersPath();
    if (!std::filesystem::exists(path)) return;

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::cerr << "[addrmanager] Failed to open " << path << " for reading" << std::endl;
        return;
    }

    std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());

    if (data.size() < 4) {
        std::cerr << "[addrmanager] Peers file too small, ignoring" << std::endl;
        return;
    }

    uint32_t count = ReadUint32(data, 0);
    size_t offset = 4;

    if (count > ADDRMAN_NEW_TABLE_SIZE + ADDRMAN_TRIED_TABLE_SIZE) {
        count = static_cast<uint32_t>(ADDRMAN_NEW_TABLE_SIZE + ADDRMAN_TRIED_TABLE_SIZE);
    }

    size_t loaded = 0;
    for (uint32_t i = 0; i < count; ++i) {
        try {
            if (offset >= data.size()) break;

            // isTried flag
            bool isTried = (data[offset] != 0);
            offset += 1;

            // source string
            if (offset + 4 > data.size()) break;
            uint32_t sourceLen = ReadUint32(data, offset);
            offset += 4;

            if (sourceLen > 256 || offset + sourceLen > data.size()) break;
            std::string source(data.begin() + offset, data.begin() + offset + sourceLen);
            offset += sourceLen;

            // NetAddr
            auto [addr, bytesRead] = NetAddr::Deserialize(data, offset, /*includeTime=*/true);
            offset += bytesRead;

            std::string key = MakeKey(addr);
            if (key == selfAddr || addr.port == 0) continue;
            if (mapAddr.count(key) > 0) continue;

            AddrInfo info;
            info.addr = addr;
            info.source = source;
            info.isTried = isTried;
            mapAddr[key] = info;

            if (isTried) {
                size_t bucket = GetTriedBucket(addr);
                auto& bkt = triedBuckets[bucket];
                if (bkt.size() < ADDRMAN_BUCKET_SIZE) {
                    bkt.push_back(key);
                }
            } else {
                size_t bucket = GetNewBucket(addr, source);
                auto& bkt = newBuckets[bucket];
                if (bkt.size() < ADDRMAN_BUCKET_SIZE) {
                    bkt.push_back(key);
                }
            }

            loaded++;
        } catch (const std::exception&) {
            break;
        }
    }

    std::cout << "[addrmanager] Loaded " << loaded << " addresses from " << path << std::endl;
}