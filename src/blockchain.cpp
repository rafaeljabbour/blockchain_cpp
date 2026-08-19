#include "blockchain.h"

#include <leveldb/iterator.h>
#include <leveldb/write_batch.h>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>

#include "blockchainIterator.h"
#include "config.h"
#include "proofOfWork.h"
#include "transactionOutput.h"
#include "utils.h"
#include "wallet.h"

// RAII type alias for BIGNUM and BIGNUM context
using BN_CTX_ptr = std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)>;
using BN_ptr = std::unique_ptr<BIGNUM, decltype(&BN_free)>;

bool Blockchain::DBExists() { return std::filesystem::exists(Config::GetBlocksPath()); }

Blockchain::Blockchain() {
    if (!DBExists()) {
        throw std::runtime_error("No existing blockchain found. Create one first.");
    }

    leveldb::DB* rawDb = nullptr;
    leveldb::Options options;
    leveldb::Status status = leveldb::DB::Open(options, Config::GetBlocksPath(), &rawDb);

    if (!status.ok()) {
        throw std::runtime_error("Error opening database: " + status.ToString());
    }

    db.reset(rawDb);

    std::string tipString;
    status = db->Get(leveldb::ReadOptions(), "l", &tipString);
    if (!status.ok()) {
        throw std::runtime_error("Error reading tip: " + status.ToString());
    }

    tip = std::vector<uint8_t>(tipString.begin(), tipString.end());

    // build block index from tip to genesis in memory
    BuildBlockIndex();

    LoadRecentTimestamps();
}

std::unique_ptr<Blockchain> Blockchain::CreateBlockchain(const std::string& address) {
    if (DBExists()) {
        throw std::runtime_error("Blockchain already exists.");
    }

    // ensure parent directory exists
    std::filesystem::create_directories(
        std::filesystem::path(Config::GetBlocksPath()).parent_path());

    leveldb::DB* rawDb = nullptr;
    leveldb::Options options;
    options.create_if_missing = true;

    leveldb::Status status = leveldb::DB::Open(options, Config::GetBlocksPath(), &rawDb);
    if (!status.ok()) {
        throw std::runtime_error("Error creating database: " + status.ToString());
    }

    // RAII wrap
    std::unique_ptr<leveldb::DB> tempDb(rawDb);

    Transaction cbtx = Transaction::NewCoinbaseTX(address, /*height=*/0, /*fees=*/0,
                                                  Consensus::GENESIS_COINBASE_DATA);
    Block genesis = Block::NewGenesisBlock(cbtx);

    std::vector<uint8_t> genesisHash = genesis.GetHash();
    std::vector<uint8_t> serialized = genesis.Serialize();

    std::vector<uint8_t> key;
    // prefix for the Block
    key.push_back('b');
    key.insert(key.end(), genesisHash.begin(), genesisHash.end());

    std::vector<uint8_t> genesisHeightKey;
    genesisHeightKey.push_back('h');
    genesisHeightKey.insert(genesisHeightKey.end(), genesisHash.begin(), genesisHash.end());

    std::vector<uint8_t> genesisHeightBytes;
    WriteUint32(genesisHeightBytes, 0);

    leveldb::WriteBatch batch;
    batch.Put(ByteArrayToSlice(key), ByteArrayToSlice(serialized));
    batch.Put("l", ByteArrayToSlice(genesisHash));
    batch.Put(ByteArrayToSlice(genesisHeightKey), ByteArrayToSlice(genesisHeightBytes));

    status = tempDb->Write(leveldb::WriteOptions(), &batch);
    if (!status.ok()) {
        throw std::runtime_error("Error writing genesis block: " + status.ToString());
    }

    // release the temp DB before constructing Blockchain, the blockchain opens it's own
    tempDb.reset();

    std::cout << "Genesis block created for address: " << address << std::endl;

    return std::make_unique<Blockchain>();
}

Block Blockchain::MineBlock(const std::vector<Transaction>& transactions) {
    // verify all transactions before mining
    for (const Transaction& tx : transactions) {
        if (!VerifyTransaction(&tx)) {
            throw std::runtime_error("Invalid transaction");
        }
    }

    std::string lastHashString;
    leveldb::Status status = db->Get(leveldb::ReadOptions(), "l", &lastHashString);

    if (!status.ok()) {
        throw std::runtime_error("Error reading last hash: " + status.ToString());
    }

    std::vector<uint8_t> lastHash(lastHashString.begin(), lastHashString.end());

    // compute the correct difficulty for the new block before running PoW
    int32_t nextBits = GetNextWorkRequired(GetChainHeight() + 1);

    Block newBlock(transactions, lastHash, nextBits);

    std::vector<uint8_t> blockKey;
    // prefix for the Block
    blockKey.push_back('b');
    std::vector<uint8_t> newHash = newBlock.GetHash();
    blockKey.insert(blockKey.end(), newHash.begin(), newHash.end());

    std::vector<uint8_t> serialized = newBlock.Serialize();

    std::vector<uint8_t> heightKey;
    heightKey.push_back('h');
    heightKey.insert(heightKey.end(), newHash.begin(), newHash.end());

    std::vector<uint8_t> newHeightBytes;
    WriteUint32(newHeightBytes, static_cast<uint32_t>(tipHeight + 1));

    leveldb::WriteBatch batch;
    batch.Put(ByteArrayToSlice(blockKey), ByteArrayToSlice(serialized));
    batch.Put("l", ByteArrayToSlice(newHash));
    batch.Put(ByteArrayToSlice(heightKey), ByteArrayToSlice(newHeightBytes));

    status = db->Write(leveldb::WriteOptions(), &batch);
    if (!status.ok()) {
        throw std::runtime_error("Error writing block: " + status.ToString());
    }

    tip = newHash;
    tipHeight++;

    // update block index in memory
    BlockIndex* idx = InsertBlockIndex(newBlock, tipHeight);
    activeChain.push_back(idx);

    PushTimestamp(newBlock.GetTimestamp());
    return newBlock;
}

void Blockchain::AddBlock(const Block& block) {
    // verify the block links to our current tip
    if (block.GetPreviousHash() != tip) {
        throw std::runtime_error("Block's previous hash does not match current tip");
    }

    // verify the block's difficulty matches what our chain requires
    int32_t expectedBits = GetNextWorkRequired(tipHeight + 1);
    if (block.GetBits() != expectedBits) {
        throw std::runtime_error(
            "Block difficulty mismatch: expected bits=" + std::to_string(expectedBits) +
            ", got bits=" + std::to_string(block.GetBits()));
    }

    // the block timestamp must exceed median-time-past of previous blocks
    int64_t mtp = GetMedianTimePast();
    if (block.GetTimestamp() <= mtp) {
        throw std::runtime_error("Block timestamp " + std::to_string(block.GetTimestamp()) +
                                 " not after median-time-past " + std::to_string(mtp));
    }

    // the block timestamp must not be more than 2 hours in the future
    int64_t now = std::time(nullptr);
    if (block.GetTimestamp() > now + Consensus::MAX_FUTURE_BLOCK_TIME) {
        throw std::runtime_error("Block timestamp " + std::to_string(block.GetTimestamp()) +
                                 " too far in the future (limit " +
                                 std::to_string(now + Consensus::MAX_FUTURE_BLOCK_TIME) + ")");
    }

    std::vector<uint8_t> blockHash = block.GetHash();

    // check if we already have this block
    std::vector<uint8_t> key;
    key.push_back('b');
    key.insert(key.end(), blockHash.begin(), blockHash.end());

    std::string existing;
    leveldb::Status status = db->Get(leveldb::ReadOptions(), ByteArrayToSlice(key), &existing);
    if (status.ok()) {
        return;
    }

    // store block and update tip atomically
    std::vector<uint8_t> serialized = block.Serialize();

    std::vector<uint8_t> heightKey;
    heightKey.push_back('h');
    heightKey.insert(heightKey.end(), blockHash.begin(), blockHash.end());

    std::vector<uint8_t> newHeightBytes;
    WriteUint32(newHeightBytes, static_cast<uint32_t>(tipHeight + 1));

    leveldb::WriteBatch batch;
    batch.Put(ByteArrayToSlice(key), ByteArrayToSlice(serialized));
    batch.Put("l", ByteArrayToSlice(blockHash));
    batch.Put(ByteArrayToSlice(heightKey), ByteArrayToSlice(newHeightBytes));

    status = db->Write(leveldb::WriteOptions(), &batch);
    if (!status.ok()) {
        throw std::runtime_error("Error writing block: " + status.ToString());
    }

    tip = blockHash;
    tipHeight++;

    // update block index in memory
    BlockIndex* idx = InsertBlockIndex(block, tipHeight);
    activeChain.push_back(idx);

    PushTimestamp(block.GetTimestamp());
}

Block Blockchain::GetBlock(const std::vector<uint8_t>& hash) const {
    std::vector<uint8_t> key;
    key.push_back('b');
    key.insert(key.end(), hash.begin(), hash.end());

    std::string serializedBlock;
    leveldb::Status status =
        db->Get(leveldb::ReadOptions(), ByteArrayToSlice(key), &serializedBlock);
    if (!status.ok()) {
        throw std::runtime_error("Block not found");
    }

    std::vector<uint8_t> data(serializedBlock.begin(), serializedBlock.end());
    return Block::Deserialize(data);
}

std::vector<std::vector<uint8_t>> Blockchain::GetBlockHashesAfter(
    const std::vector<uint8_t>& afterHash) const {
    int32_t afterHeight = GetBlockHeight(afterHash);
    if (afterHeight < 0) {
        // peer is on a different chain, we can't help them sync
        return {};
    }

    std::vector<std::vector<uint8_t>> result;
    for (int32_t h = afterHeight + 1; h < static_cast<int32_t>(activeChain.size()); h++) {
        result.push_back(activeChain[static_cast<size_t>(h)]->hash);
    }

    return result;
}

std::map<std::string, TXOutputs> Blockchain::FindUTXO() {
    std::map<std::string, TXOutputs> UTXO;
    std::map<std::string, std::vector<int>> spentTXOs;
    BlockchainIterator bci = Iterator();

    while (bci.hasNext()) {
        Block block = bci.Next();
        int32_t height = GetBlockHeight(block.GetHash());

        for (const Transaction& tx : block.GetTransactions()) {
            std::string txID = ByteArrayToHexString(tx.GetID());
            TXOutputs outs;

            for (size_t outIdx = 0; outIdx < tx.GetVout().size(); outIdx++) {
                const TransactionOutput& out = tx.GetVout()[outIdx];

                bool wasSpent = false;
                // check if the output was spent
                if (spentTXOs.count(txID)) {
                    for (int spentOutIdx : spentTXOs[txID]) {
                        if (spentOutIdx == static_cast<int>(outIdx)) {
                            wasSpent = true;
                            break;
                        }
                    }
                }
                if (!wasSpent) {
                    outs.outputs[static_cast<int>(outIdx)] = out;
                }
            }

            if (!outs.outputs.empty()) {
                // this is for the maturity enforcement
                outs.isCoinbase = tx.IsCoinbase();
                outs.blockHeight = height;

                UTXO[txID] = outs;
            }

            // gather spent outputs
            if (!tx.IsCoinbase()) {
                for (const TransactionInput& in : tx.GetVin()) {
                    std::string inputTxID = ByteArrayToHexString(in.GetTxid());
                    spentTXOs[inputTxID].push_back(in.GetVout());
                }
            }
        }
    }

    return UTXO;
}

Transaction Blockchain::FindTransaction(const std::vector<uint8_t>& ID) {
    BlockchainIterator bci = Iterator();

    while (bci.hasNext()) {
        Block block = bci.Next();

        for (const Transaction& tx : block.GetTransactions()) {
            if (tx.GetID() == ID) {
                return tx;
            }
        }
    }

    throw std::runtime_error("Transaction not found");
}

std::pair<Transaction, int32_t> Blockchain::FindTransactionWithHeight(
    const std::vector<uint8_t>& ID) {
    BlockchainIterator bci = Iterator();

    while (bci.hasNext()) {
        Block block = bci.Next();

        for (const Transaction& tx : block.GetTransactions()) {
            if (tx.GetID() == ID) {
                int32_t height = GetBlockHeight(block.GetHash());
                return {tx, height};
            }
        }
    }

    throw std::runtime_error("Transaction not found");
}

void Blockchain::SignTransaction(Transaction* tx, Wallet* wallet) {
    std::map<std::string, Transaction> prevTXs;

    // collect all previous transactions being spent, the inputs this output is spending
    for (const auto& vin : tx->GetVin()) {
        Transaction prevTX = FindTransaction(vin.GetTxid());
        prevTXs.insert({ByteArrayToHexString(prevTX.GetID()), prevTX});
    }

    wallet->SignTransaction(tx, prevTXs);
}

std::optional<int64_t> Blockchain::VerifyTransaction(const Transaction* tx) {
    if (tx->IsCoinbase()) return 0;

    if (tx->GetVin().empty() || tx->GetVout().empty()) return std::nullopt;

    std::map<std::string, Transaction> prevTXs;
    int32_t currentHeight = GetChainHeight();

    // collect all previous transactions being spent, the inputs this output is spending
    for (const auto& vin : tx->GetVin()) {
        auto [prevTX, prevHeight] = FindTransactionWithHeight(vin.GetTxid());

        // can't spend unless coinbase is mature
        if (prevTX.IsCoinbase()) {
            int32_t depth = currentHeight - prevHeight;
            if (depth < Consensus::COINBASE_MATURITY) {
                return std::nullopt;
            }
        }

        prevTXs.insert({ByteArrayToHexString(prevTX.GetID()), prevTX});
    }

    // compute fee without a second DB lookup
    int64_t fee = tx->CalculateFee(prevTXs);
    if (fee < 0) return std::nullopt;

    if (!tx->Verify(prevTXs)) return std::nullopt;
    return fee;
}

std::optional<int64_t> Blockchain::VerifyTransaction(
    const Transaction* tx, const std::map<std::string, Transaction>& blockCtx) {
    if (tx->IsCoinbase()) return 0;

    if (tx->GetVin().empty() || tx->GetVout().empty()) return std::nullopt;

    std::map<std::string, Transaction> prevTXs;

    int32_t spendHeight = GetChainHeight() + 1;

    // collect all previous transactions being spent, the inputs this output is spending
    for (const auto& vin : tx->GetVin()) {
        std::string txidHex = ByteArrayToHexString(vin.GetTxid());

        // check for intra block spending first
        auto ctxIt = blockCtx.find(txidHex);
        if (ctxIt != blockCtx.end()) {
            if (ctxIt->second.IsCoinbase()) {
                return std::nullopt;
            }
            prevTXs.insert({txidHex, ctxIt->second});
        } else {
            auto [prevTX, prevHeight] = FindTransactionWithHeight(vin.GetTxid());

            // can't spend unless coinbase is mature
            if (prevTX.IsCoinbase()) {
                int32_t depth = spendHeight - prevHeight;
                if (depth < Consensus::COINBASE_MATURITY) {
                    return std::nullopt;
                }
            }

            prevTXs.insert({ByteArrayToHexString(prevTX.GetID()), prevTX});
        }
    }

    int64_t fee = tx->CalculateFee(prevTXs);
    if (fee < 0) return std::nullopt;

    if (!tx->Verify(prevTXs)) return std::nullopt;
    return fee;
}

BlockchainIterator Blockchain::Iterator() const { return BlockchainIterator(tip, db.get()); }

int32_t Blockchain::GetChainHeight() const { return tipHeight; }

int32_t Blockchain::GetBlockHeight(const std::vector<uint8_t>& hash) const {
    std::string hexHash = ByteArrayToHexString(hash);
    auto it = mapBlockIndex.find(hexHash);
    if (it == mapBlockIndex.end()) return -1;
    return it->second->height;
}

std::vector<uint8_t> Blockchain::GetBlockHashByHeight(int32_t height) const {
    if (height < 0 || height >= static_cast<int32_t>(activeChain.size())) {
        return {};
    }
    return activeChain[static_cast<size_t>(height)]->hash;
}

const BlockIndex* Blockchain::GetBlockIndex(const std::vector<uint8_t>& hash) const {
    std::string hexHash = ByteArrayToHexString(hash);
    auto it = mapBlockIndex.find(hexHash);
    if (it == mapBlockIndex.end()) return nullptr;
    return it->second.get();
}

BlockIndex* Blockchain::InsertBlockIndex(const Block& block, int32_t height) {
    std::string hexHash = ByteArrayToHexString(block.GetHash());

    // already exists
    auto it = mapBlockIndex.find(hexHash);
    if (it != mapBlockIndex.end()) return it->second.get();

    auto idx = std::make_unique<BlockIndex>();
    idx->hash = block.GetHash();
    idx->previousHash = block.GetPreviousHash();
    idx->height = height;
    idx->timestamp = block.GetTimestamp();
    idx->bits = block.GetBits();
    idx->nonce = block.GetNonce();
    idx->txCount = block.GetTransactions().size();

    // link parent
    std::string prevHex = ByteArrayToHexString(block.GetPreviousHash());
    auto prevIt = mapBlockIndex.find(prevHex);
    if (prevIt != mapBlockIndex.end()) {
        idx->prev = prevIt->second.get();
    }

    BlockIndex* raw = idx.get();
    mapBlockIndex[hexHash] = std::move(idx);
    return raw;
}

void Blockchain::BuildBlockIndex() {
    // walk from tip to genesis, collecting blocks in reverse
    std::vector<Block> chain;
    std::vector<uint8_t> current = tip;
    static const std::vector<uint8_t> zeroHash(32, 0);

    while (current != zeroHash) {
        Block block = GetBlock(current);
        chain.push_back(std::move(block));
        current = chain.back().GetPreviousHash();
    }

    // reverse so genesis is first
    std::reverse(chain.begin(), chain.end());

    tipHeight = static_cast<int32_t>(chain.size()) - 1;
    activeChain.reserve(chain.size());

    for (size_t i = 0; i < chain.size(); i++) {
        BlockIndex* idx = InsertBlockIndex(chain[i], static_cast<int32_t>(i));
        activeChain.push_back(idx);
    }

    std::cout << "[blockchain] Built in-memory block index: " << activeChain.size()
              << " blocks (height " << tipHeight << ")" << std::endl;
}

void Blockchain::LoadRecentTimestamps() {
    recentTimestamps.clear();
    std::vector<uint8_t> current = tip;

    for (int32_t i = 0; i < Consensus::MEDIAN_TIME_SPAN && current != std::vector<uint8_t>(32, 0);
         ++i) {
        Block block = GetBlock(current);
        recentTimestamps.push_back(block.GetTimestamp());
        current = block.GetPreviousHash();
    }
}

void Blockchain::PushTimestamp(int64_t ts) {
    recentTimestamps.push_front(ts);
    while (static_cast<int32_t>(recentTimestamps.size()) > Consensus::MEDIAN_TIME_SPAN) {
        recentTimestamps.pop_back();
    }
}

int64_t Blockchain::GetMedianTimePast() const {
    if (recentTimestamps.empty()) {
        return 0;
    }

    std::vector<int64_t> sorted(recentTimestamps.begin(), recentTimestamps.end());
    std::sort(sorted.begin(), sorted.end());
    return sorted[sorted.size() / 2];
}

int32_t Blockchain::GetNextWorkRequired(int32_t nextBlockHeight) const {
    // during genesis creation path
    if (tip.empty() || tip == std::vector<uint8_t>(32, 0) || activeChain.empty()) {
        return Consensus::INITIAL_BITS;
    }

    const BlockIndex* tipIdx = activeChain.back();

    // after some time we need to adjust the difficulty of the next blocks
    if (nextBlockHeight % Consensus::RETARGET_INTERVAL != 0) {
        return tipIdx->bits;
    }

    // walk back RETARGET_INTERVAL − 1 steps using block index in memory
    const BlockIndex* anchorIdx = tipIdx;
    for (int32_t i = 0; i < Consensus::RETARGET_INTERVAL - 1; ++i) {
        if (!anchorIdx->prev) {
            return tipIdx->bits;
        }
        anchorIdx = anchorIdx->prev;
    }

    int64_t actualTimespan = tipIdx->timestamp - anchorIdx->timestamp;

    // 4x adjustment cap to prevent any extreme changes
    actualTimespan = std::max(actualTimespan, Consensus::TARGET_TIMESPAN / 4);
    actualTimespan = std::min(actualTimespan, Consensus::TARGET_TIMESPAN * 4);

    int32_t oldBits = tipIdx->bits;

    // oldTarget = 1 << (256 − oldBits)
    // newTarget = oldTarget × actualTimespan / TARGET_TIMESPAN
    BN_CTX_ptr ctx(BN_CTX_new(), BN_CTX_free);
    BN_ptr oldTarget(BN_new(), BN_free);
    BN_ptr newTarget(BN_new(), BN_free);
    BN_ptr bnActual(BN_new(), BN_free);
    BN_ptr bnExpected(BN_new(), BN_free);

    if (!ctx || !oldTarget || !newTarget || !bnActual || !bnExpected) {
        throw std::runtime_error("Failed to allocate BIGNUM resources during retarget");
    }

    BN_one(oldTarget.get());
    BN_lshift(oldTarget.get(), oldTarget.get(), 256 - oldBits);

    BN_set_word(bnActual.get(), static_cast<BN_ULONG>(actualTimespan));
    BN_set_word(bnExpected.get(), static_cast<BN_ULONG>(Consensus::TARGET_TIMESPAN));

    // newTarget = (old target × actual time) / expected time
    BN_mul(newTarget.get(), oldTarget.get(), bnActual.get(), ctx.get());
    BN_div(newTarget.get(), nullptr, newTarget.get(), bnExpected.get(), ctx.get());

    // convert BIGNUM back to bits
    int32_t newBits = 256 - static_cast<int32_t>(BN_num_bits(newTarget.get()));
    newBits = std::max(Consensus::MIN_BITS, std::min(Consensus::MAX_BITS, newBits));

    std::cout << "[blockchain] Retarget at height " << nextBlockHeight << ": bits " << oldBits
              << " -> " << newBits << "  (actual=" << actualTimespan << "s"
              << ", expected=" << Consensus::TARGET_TIMESPAN << "s)" << std::endl;

    return newBits;
}