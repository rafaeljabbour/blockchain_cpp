#ifndef ADDRMANAGER_H
#define ADDRMANAGER_H

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "netAddr.h"

// we exclude stale addresses, older than max age
inline constexpr uint32_t ADDR_MAX_AGE_SECS = 3 * 60 * 60;  // 3 hours

// how many addresses we return in response to a getaddr request
inline constexpr size_t ADDR_GETADDR_MAX = 1000;

// bucket counts and sizes
inline constexpr size_t ADDRMAN_NEW_BUCKET_COUNT = 256;
inline constexpr size_t ADDRMAN_TRIED_BUCKET_COUNT = 64;
inline constexpr size_t ADDRMAN_BUCKET_SIZE = 64;

// total capacities: 256*64 = 16384 for new table and 64*64 = 4096 for tried table
inline constexpr size_t ADDRMAN_NEW_TABLE_SIZE = ADDRMAN_NEW_BUCKET_COUNT * ADDRMAN_BUCKET_SIZE;
inline constexpr size_t ADDRMAN_TRIED_TABLE_SIZE = ADDRMAN_TRIED_BUCKET_COUNT * ADDRMAN_BUCKET_SIZE;

// internal entry stored in the addr manager
struct AddrInfo {
        NetAddr addr;
        std::string source;    // "ip:port" of the peer that told us about this address
        int32_t attempts = 0;  // connection attempts since last success
        bool isTried = false;  // true if we've successfully connected
};

// bucketed address manager using hashing for bucket selection
class AddrManager {
    private:
        mutable std::mutex mtx;

        // all known addresses keyed by "ip:port"
        std::unordered_map<std::string, AddrInfo> mapAddr;

        // new table: bucket[i] holds keys of addresses in that bucket
        std::array<std::vector<std::string>, ADDRMAN_NEW_BUCKET_COUNT> newBuckets;

        // tried table: bucket[i] holds keys of addresses in that bucket
        std::array<std::vector<std::string>, ADDRMAN_TRIED_BUCKET_COUNT> triedBuckets;

        // we prevent storing our own listening address
        std::string selfAddr;

        // returns "ip:port" key for a NetAddr
        static std::string MakeKey(const NetAddr& addr);

        // extracts IPv4 string from a NetAddr's mapped IPv6 field
        static std::string ExtractIPv4(const NetAddr& addr);

        // returns the /16 group string for an address (e.g. "192.168")
        static std::string GetGroup(const NetAddr& addr);

        // deterministic bucket selection for the new table
        static size_t GetNewBucket(const NetAddr& addr, const std::string& source);

        // deterministic bucket selection for the tried table
        static size_t GetTriedBucket(const NetAddr& addr);

        // adds to the new table bucket, evicting if full
        void AddToNewBucket(const std::string& key, size_t bucket);

        // moves an entry from new to tried table
        void MoveToTried(const std::string& key);

    public:
        AddrManager() = default;
        ~AddrManager() = default;

        // prevent copying
        AddrManager(const AddrManager&) = delete;
        AddrManager& operator=(const AddrManager&) = delete;

        void SetSelfAddr(const std::string& ip, uint16_t port);

        // add an address learned from a specific source peer
        void Add(const NetAddr& addr, const std::string& source = "");
        void AddMultiple(const std::vector<NetAddr>& addrs, const std::string& source = "");

        // mark an address as successfully connected (moves to tried table)
        void MarkGood(const std::string& ip, uint16_t port);

        void Remove(const std::string& ip, uint16_t port);

        std::vector<NetAddr> GetRandomAddresses(size_t count,
                                                const std::vector<std::string>& excludeAddrs) const;
        std::vector<NetAddr> GetAddressesForGossip() const;

        size_t Size() const;
        size_t NewSize() const;
        size_t TriedSize() const;

        bool Contains(const std::string& ip, uint16_t port) const;

        // persist address book to disk
        void SaveToFile() const;
        void LoadFromFile();
};

#endif