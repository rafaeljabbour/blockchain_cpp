#ifndef BLOCKINDEX_H
#define BLOCKINDEX_H

#include <cstdint>
#include <vector>

// block metadata stored in memory
struct BlockIndex {
        std::vector<uint8_t> hash;
        std::vector<uint8_t> previousHash;
        int32_t height = -1;
        int64_t timestamp = 0;
        int32_t bits = 0;
        int32_t nonce = 0;
        size_t txCount = 0;

        // pointer to parent block's index entry
        BlockIndex* prev = nullptr;
};

#endif