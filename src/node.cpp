#include "node.h"

#include <chrono>
#include <iostream>
#include <random>
#include <set>
#include <stdexcept>

#include "addrManager.h"
#include "base58.h"
#include "blockchain.h"
#include "blockchainIterator.h"
#include "config.h"
#include "merkleTree.h"
#include "message.h"
#include "messageAddr.h"
#include "messageGetBlocks.h"
#include "messageInv.h"
#include "messagePing.h"
#include "messageVerack.h"
#include "messageVersion.h"
#include "overflow.h"
#include "proofOfWork.h"
#include "serialization.h"
#include "transaction.h"
#include "utxoSet.h"
#include "wallet.h"
#include "wallets.h"

using json = nlohmann::json;

Node::Node(const std::string& ip, uint16_t port, uint16_t rpcPort, const std::string& minerAddress)
    : port(port),
      ip(ip),
      server(port),
      running(false),
      blockchainHeight(-1),
      rpcServer(rpcPort),
      minerAddress(minerAddress) {
    // open persistent blockchain handle if the database exists
    if (Blockchain::DBExists()) {
        try {
            blockchain = std::make_unique<Blockchain>();
            blockchainHeight.store(blockchain->GetChainHeight());
        } catch (const std::exception& e) {
            std::cerr << "[node] Warning: could not open blockchain: " << e.what() << std::endl;
        }
    }

    RegisterRPCMethods();
}

Node::~Node() { Stop(); }

bool Node::VerifyTransaction(const Transaction& tx) {
    // coinbase transactions are created by consensus only
    if (tx.IsCoinbase()) {
        return false;
    }

    // at least one input
    if (tx.GetVin().empty()) {
        return false;
    }

    // at least one output
    if (tx.GetVout().empty()) {
        return false;
    }

    return true;
}

void Node::RegisterRPCMethods() {
    rpcServer.RegisterMethod("getmempool", [this](const json&) -> json {
        auto ids = mempool.GetTransactionIDs();
        json result;
        result["size"] = ids.size();
        result["transactions"] = std::move(ids);

        return result;
    });

    rpcServer.RegisterMethod("getblockcount",
                             [this](const json&) -> json { return blockchainHeight.load(); });

    rpcServer.RegisterMethod("getsyncing", [this](const json&) -> json {
        json result;
        result["syncing"] = syncing.load();
        result["height"] = blockchainHeight.load();
        if (syncing) {
            std::lock_guard<std::mutex> lock(blockchainMutex);
            result["syncPeer"] = syncPeerAddr;
        }
        return result;
    });

    // build and submit a transaction from a local wallet address to the mempool
    rpcServer.RegisterMethod("sendtx", [this](const json& params) -> json {
        std::string from = params.value("from", "");
        std::string to = params.value("to", "");
        int64_t amount = params.value("amount", static_cast<int64_t>(0));

        if (from.empty()) throw std::runtime_error("Missing 'from' parameter");
        if (to.empty()) throw std::runtime_error("Missing 'to' parameter");
        if (amount <= 0) throw std::runtime_error("'amount' must be positive");

        if (!Wallet::ValidateAddress(from)) throw std::runtime_error("Invalid 'from' address");
        if (!Wallet::ValidateAddress(to)) throw std::runtime_error("Invalid 'to' address");

        Wallets wallets;
        Wallet* wallet = wallets.GetWallet(from);
        if (!wallet) throw std::runtime_error("Wallet not found for address: " + from);

        Transaction tx;
        double feeRate = 0.0;
        {
            std::lock_guard<std::mutex> lock(blockchainMutex);
            if (!blockchain) throw std::runtime_error("No blockchain available");
            UTXOSet utxoSet(blockchain.get());
            tx = Transaction::NewUTXOTransaction(wallet, blockchain.get(), to, amount, &utxoSet);

            auto fee = blockchain->VerifyTransaction(&tx);
            if (!fee) throw std::runtime_error("Transaction failed verification after signing");

            size_t txSize = tx.Serialize().size();
            feeRate = txSize > 0 ? static_cast<double>(*fee) / static_cast<double>(txSize) : 0.0;
        }

        std::string txid = ByteArrayToHexString(tx.GetID());

        if (mempool.Contains(txid)) {
            return json{{"txid", txid}, {"status", "already in mempool"}};
        }

        if (!mempool.AddTransaction(tx, feeRate)) {
            return json{{"error", "mempool full, fee rate too low"}};
        }
        minerCV.notify_one();
        RelayTransaction(tx, "");

        std::cout << "[rpc] sendtx: submitted tx " << txid << std::endl;
        return json{{"txid", txid}};
    });

    // a lightweight (SPV) client can verify the proof without the full blockchain
    rpcServer.RegisterMethod("getmerkleproof", [this](const json& params) -> json {
        std::string txidHex = params.value("txid", "");
        if (txidHex.empty()) throw std::runtime_error("Missing 'txid' parameter");

        std::vector<uint8_t> txid = HexStringToByteArray(txidHex);

        std::lock_guard<std::mutex> lock(blockchainMutex);
        if (!blockchain) throw std::runtime_error("No blockchain available");

        // scan newest to oldest
        BlockchainIterator bci = blockchain->Iterator();

        while (bci.hasNext()) {
            Block block = bci.Next();
            const auto& txs = block.GetTransactions();

            for (uint32_t i = 0; i < static_cast<uint32_t>(txs.size()); i++) {
                if (txs[i].GetID() != txid) {
                    continue;
                }

                MerkleTree tree(txs);
                MerkleProof proof = tree.GenerateProof(i);
                proof.txid = txid;
                proof.blockHash = block.GetHash();
                proof.blockHeight =
                    static_cast<uint32_t>(blockchain->GetBlockHeight(block.GetHash()));

                json path = json::array();
                for (const auto& step : proof.path) {
                    path.push_back(
                        {{"hash", ByteArrayToHexString(step.hash)}, {"isLeft", step.isLeft}});
                }

                return json{{"txid", txidHex},
                            {"txHash", ByteArrayToHexString(proof.txHash)},
                            {"txIndex", proof.txIndex},
                            {"blockHash", ByteArrayToHexString(proof.blockHash)},
                            {"blockHeight", proof.blockHeight},
                            {"merkleRoot", ByteArrayToHexString(proof.merkleRoot)},
                            {"path", path}};
            }
        }

        throw std::runtime_error("Transaction not found: " + txidHex);
    });

    // mine one block from the current mempool on demand
    rpcServer.RegisterMethod("mine", [this](const json& params) -> json {
        std::string address = params.value("address", "");
        if (address.empty()) throw std::runtime_error("Missing 'address' parameter");
        if (!Wallet::ValidateAddress(address)) throw std::runtime_error("Invalid miner address");

        MineBlock(address);

        std::string tipHash;
        {
            std::lock_guard<std::mutex> lock(blockchainMutex);
            if (blockchain) tipHash = ByteArrayToHexString(blockchain->GetTip());
        }

        return json{{"hash", tipHash}, {"height", blockchainHeight.load()}};
    });

    rpcServer.RegisterMethod("getpeerinfo", [this](const json&) -> json {
        json result;

        size_t inbound = 0;
        size_t outbound = 0;
        json peersArray = json::array();

        {
            std::lock_guard<std::mutex> lock(peersMutex);
            for (const auto& peerState : peers) {
                bool connected = peerState->peer->IsConnected();

                if (connected) {
                    if (peerState->isOutbound) {
                        outbound++;
                    } else {
                        inbound++;
                    }
                }

                json peerInfo;
                peerInfo["addr"] = peerState->peer->GetRemoteAddress();
                peerInfo["connected"] = connected;
                peerInfo["inbound"] = !peerState->isOutbound;
                peerInfo["handshake"] = peerState->handshakeComplete;
                peerInfo["height"] = peerState->remoteHeight;
                peerInfo["version"] = peerState->protocolVersion;
                peerInfo["useragent"] = peerState->userAgent;
                peerInfo["services"] = peerState->services;

                peersArray.push_back(std::move(peerInfo));
            }
        }

        result["total"] = inbound + outbound;
        result["inbound"] = inbound;
        result["outbound"] = outbound;
        result["address_book_size"] = addrManager.Size();
        result["address_book_new"] = addrManager.NewSize();
        result["address_book_tried"] = addrManager.TriedSize();
        result["peers"] = std::move(peersArray);

        return result;
    });

    // returns full block data by hash
    rpcServer.RegisterMethod("getblock", [this](const json& params) -> json {
        std::string hashHex = params.value("hash", "");
        if (hashHex.empty()) throw std::runtime_error("Missing 'hash' parameter");

        std::vector<uint8_t> hash = HexStringToByteArray(hashHex);

        std::lock_guard<std::mutex> lock(blockchainMutex);
        if (!blockchain) throw std::runtime_error("No blockchain available");

        Block block = blockchain->GetBlock(hash);
        int32_t height = blockchain->GetBlockHeight(hash);

        json txArray = json::array();
        for (const Transaction& tx : block.GetTransactions()) {
            json txObj;
            txObj["txid"] = ByteArrayToHexString(tx.GetID());
            txObj["coinbase"] = tx.IsCoinbase();

            json vins = json::array();
            for (const auto& in : tx.GetVin()) {
                json vin;
                vin["txid"] = ByteArrayToHexString(in.GetTxid());
                vin["vout"] = in.GetVout();
                vins.push_back(std::move(vin));
            }
            txObj["vin"] = std::move(vins);

            json vouts = json::array();
            for (size_t i = 0; i < tx.GetVout().size(); i++) {
                const auto& out = tx.GetVout()[i];
                json vout;
                vout["n"] = i;
                vout["value"] = out.GetValue();
                vout["pubkeyhash"] = ByteArrayToHexString(out.GetPubKeyHash());
                vouts.push_back(std::move(vout));
            }
            txObj["vout"] = std::move(vouts);
            txArray.push_back(std::move(txObj));
        }

        return json{{"hash", hashHex},
                    {"height", height},
                    {"previoushash", ByteArrayToHexString(block.GetPreviousHash())},
                    {"timestamp", block.GetTimestamp()},
                    {"bits", block.GetBits()},
                    {"nonce", block.GetNonce()},
                    {"tx_count", block.GetTransactions().size()},
                    {"tx", std::move(txArray)}};
    });

    // returns full block data by height
    rpcServer.RegisterMethod("getblockbyheight", [this](const json& params) -> json {
        if (!params.contains("height")) throw std::runtime_error("Missing 'height' parameter");
        int32_t height = params["height"].get<int32_t>();

        std::lock_guard<std::mutex> lock(blockchainMutex);
        if (!blockchain) throw std::runtime_error("No blockchain available");

        if (height < 0 || height > blockchain->GetChainHeight()) {
            throw std::runtime_error("Height out of range");
        }

        std::vector<uint8_t> hash = blockchain->GetBlockHashByHeight(height);
        if (hash.empty()) {
            throw std::runtime_error("Block not found at height " + std::to_string(height));
        }

        // delegate to getblock logic by calling GetBlock directly
        Block block = blockchain->GetBlock(hash);

        json txArray = json::array();
        for (const Transaction& tx : block.GetTransactions()) {
            json txObj;
            txObj["txid"] = ByteArrayToHexString(tx.GetID());
            txObj["coinbase"] = tx.IsCoinbase();

            json vins = json::array();
            for (const auto& in : tx.GetVin()) {
                json vin;
                vin["txid"] = ByteArrayToHexString(in.GetTxid());
                vin["vout"] = in.GetVout();
                vins.push_back(std::move(vin));
            }
            txObj["vin"] = std::move(vins);

            json vouts = json::array();
            for (size_t i = 0; i < tx.GetVout().size(); i++) {
                const auto& out = tx.GetVout()[i];
                json vout;
                vout["n"] = i;
                vout["value"] = out.GetValue();
                vout["pubkeyhash"] = ByteArrayToHexString(out.GetPubKeyHash());
                vouts.push_back(std::move(vout));
            }
            txObj["vout"] = std::move(vouts);
            txArray.push_back(std::move(txObj));
        }

        return json{{"hash", ByteArrayToHexString(hash)},
                    {"height", height},
                    {"previoushash", ByteArrayToHexString(block.GetPreviousHash())},
                    {"timestamp", block.GetTimestamp()},
                    {"bits", block.GetBits()},
                    {"nonce", block.GetNonce()},
                    {"tx_count", block.GetTransactions().size()},
                    {"tx", std::move(txArray)}};
    });

    // returns transaction details by txid, searches blockchain then mempool
    rpcServer.RegisterMethod("gettransaction", [this](const json& params) -> json {
        std::string txidHex = params.value("txid", "");
        if (txidHex.empty()) throw std::runtime_error("Missing 'txid' parameter");

        // check mempool first (fast)
        auto mempoolTx = mempool.FindTransaction(txidHex);
        if (mempoolTx) {
            const Transaction& tx = *mempoolTx;
            json vins = json::array();
            for (const auto& in : tx.GetVin()) {
                vins.push_back(
                    {{"txid", ByteArrayToHexString(in.GetTxid())}, {"vout", in.GetVout()}});
            }

            json vouts = json::array();
            for (size_t i = 0; i < tx.GetVout().size(); i++) {
                const auto& out = tx.GetVout()[i];
                vouts.push_back({{"n", i},
                                 {"value", out.GetValue()},
                                 {"pubkeyhash", ByteArrayToHexString(out.GetPubKeyHash())}});
            }

            return json{{"txid", txidHex},
                        {"coinbase", tx.IsCoinbase()},
                        {"confirmations", 0},
                        {"vin", std::move(vins)},
                        {"vout", std::move(vouts)}};
        }

        // search blockchain
        std::vector<uint8_t> txid = HexStringToByteArray(txidHex);

        std::lock_guard<std::mutex> lock(blockchainMutex);
        if (!blockchain) throw std::runtime_error("No blockchain available");

        auto [tx, txHeight] = blockchain->FindTransactionWithHeight(txid);
        int32_t confirmations = blockchain->GetChainHeight() - txHeight + 1;

        json vins = json::array();
        for (const auto& in : tx.GetVin()) {
            vins.push_back({{"txid", ByteArrayToHexString(in.GetTxid())}, {"vout", in.GetVout()}});
        }

        json vouts = json::array();
        for (size_t i = 0; i < tx.GetVout().size(); i++) {
            const auto& out = tx.GetVout()[i];
            vouts.push_back({{"n", i},
                             {"value", out.GetValue()},
                             {"pubkeyhash", ByteArrayToHexString(out.GetPubKeyHash())}});
        }

        return json{{"txid", txidHex},
                    {"coinbase", tx.IsCoinbase()},
                    {"blockhash", ByteArrayToHexString(blockchain->GetBlockHashByHeight(txHeight))},
                    {"blockheight", txHeight},
                    {"confirmations", confirmations},
                    {"vin", std::move(vins)},
                    {"vout", std::move(vouts)}};
    });

    // returns the balance for an address by scanning the UTXO set
    rpcServer.RegisterMethod("getbalance", [this](const json& params) -> json {
        std::string address = params.value("address", "");
        if (address.empty()) throw std::runtime_error("Missing 'address' parameter");
        if (!Wallet::ValidateAddress(address))
            throw std::runtime_error("Invalid address: " + address);

        std::vector<uint8_t> decoded = Base58DecodeStr(address);
        std::vector<uint8_t> pubKeyHash(decoded.begin() + 1, decoded.end() - ADDRESS_CHECKSUM_LEN);

        std::lock_guard<std::mutex> lock(blockchainMutex);
        if (!blockchain) throw std::runtime_error("No blockchain available");

        UTXOSet utxoSet(blockchain.get());
        std::vector<TransactionOutput> utxos = utxoSet.FindUTXO(pubKeyHash);

        int64_t balance = 0;
        for (const TransactionOutput& out : utxos) {
            balance += out.GetValue();
        }

        return json{{"address", address}, {"balance", balance}};
    });

    // returns all unspent outputs for an address
    rpcServer.RegisterMethod("listunspent", [this](const json& params) -> json {
        std::string address = params.value("address", "");
        if (address.empty()) throw std::runtime_error("Missing 'address' parameter");
        if (!Wallet::ValidateAddress(address))
            throw std::runtime_error("Invalid address: " + address);

        std::vector<uint8_t> decoded = Base58DecodeStr(address);
        std::vector<uint8_t> pubKeyHash(decoded.begin() + 1, decoded.end() - ADDRESS_CHECKSUM_LEN);

        std::lock_guard<std::mutex> lock(blockchainMutex);
        if (!blockchain) throw std::runtime_error("No blockchain available");

        UTXOSet utxoSet(blockchain.get());
        std::vector<TransactionOutput> utxos = utxoSet.FindUTXO(pubKeyHash);

        int64_t total = 0;
        json utxoArray = json::array();
        for (const TransactionOutput& out : utxos) {
            utxoArray.push_back({{"value", out.GetValue()},
                                 {"pubkeyhash", ByteArrayToHexString(out.GetPubKeyHash())}});
            total += out.GetValue();
        }

        return json{{"address", address},
                    {"total", total},
                    {"count", utxoArray.size()},
                    {"utxos", std::move(utxoArray)}};
    });

    // validates an address without needing the wallet
    rpcServer.RegisterMethod("validateaddress", [](const json& params) -> json {
        std::string address = params.value("address", "");
        if (address.empty()) throw std::runtime_error("Missing 'address' parameter");

        bool valid = Wallet::ValidateAddress(address);
        json result = {{"address", address}, {"isvalid", valid}};

        if (valid) {
            std::vector<uint8_t> decoded = Base58DecodeStr(address);
            result["version"] = decoded[0];
            std::vector<uint8_t> pubKeyHash(decoded.begin() + 1,
                                            decoded.end() - ADDRESS_CHECKSUM_LEN);
            result["pubkeyhash"] = ByteArrayToHexString(pubKeyHash);
        }

        return result;
    });

    // returns the block hash at a given height
    rpcServer.RegisterMethod("getblockhash", [this](const json& params) -> json {
        if (!params.contains("height")) throw std::runtime_error("Missing 'height' parameter");
        int32_t height = params["height"].get<int32_t>();

        std::lock_guard<std::mutex> lock(blockchainMutex);
        if (!blockchain) throw std::runtime_error("No blockchain available");

        if (height < 0 || height > blockchain->GetChainHeight()) {
            throw std::runtime_error("Height out of range");
        }

        std::vector<uint8_t> hash = blockchain->GetBlockHashByHeight(height);
        if (hash.empty()) {
            throw std::runtime_error("Block not found at height " + std::to_string(height));
        }

        return json{{"height", height}, {"hash", ByteArrayToHexString(hash)}};
    });

    // returns basic chain info
    rpcServer.RegisterMethod("getblockchaininfo", [this](const json&) -> json {
        std::lock_guard<std::mutex> lock(blockchainMutex);
        if (!blockchain) throw std::runtime_error("No blockchain available");

        int32_t height = blockchain->GetChainHeight();
        std::string tipHash = ByteArrayToHexString(blockchain->GetTip());

        Block tipBlock = blockchain->GetBlock(blockchain->GetTip());

        return json{{"chain", "main"},
                    {"blocks", height},
                    {"bestblockhash", tipHash},
                    {"difficulty", tipBlock.GetBits()},
                    {"mediantimepast", tipBlock.GetTimestamp()},
                    {"syncing", syncing.load()}};
    });
}

void Node::SendVersion(PeerState& peerState) {
    MessageVersion version(peerState.peer->GetRemoteIP(), peerState.peer->GetRemotePort(), ip, port,
                           blockchainHeight, true);

    Message msg(MAGIC_CUSTOM, CMD_VERSION, version.Serialize());
    peerState.peer->SendMessage(msg);
    peerState.versionSent = true;

    std::cout << "[node] Sent version (height=" << blockchainHeight << ") to "
              << peerState.peer->GetRemoteAddress() << std::endl;
}

void Node::HandleVersion(PeerState& peerState, const std::vector<uint8_t>& payload) {
    MessageVersion remoteVersion = MessageVersion::Deserialize(payload);

    peerState.versionReceived = true;
    peerState.remoteHeight = remoteVersion.GetStartHeight();
    peerState.services = remoteVersion.GetServices();
    peerState.userAgent = remoteVersion.GetUserAgent();
    peerState.protocolVersion = remoteVersion.GetVersion();
    peerState.listenAddr = remoteVersion.GetAddrFrom();

    std::cout << "[node] Received version from " << peerState.peer->GetRemoteAddress()
              << " (height=" << remoteVersion.GetStartHeight()
              << ", agent=" << remoteVersion.GetUserAgent() << ")" << std::endl;

    // send version if we're receiving side
    if (!peerState.versionSent) {
        SendVersion(peerState);
    }

    // acknowledge their version
    peerState.peer->SendMessage(CreateVerackMessage());
    std::cout << "[node] Sent verack to " << peerState.peer->GetRemoteAddress() << std::endl;

    // compare heights and initiate sync if behind
    if (remoteVersion.GetStartHeight() > blockchainHeight) {
        std::cout << "[node] Peer " << peerState.peer->GetRemoteAddress() << " has more blocks ("
                  << remoteVersion.GetStartHeight() << " vs our " << blockchainHeight << ")"
                  << std::endl;

        if (!syncing && blockchain) {
            Message getBlocksMsg;
            bool shouldSync = false;
            {
                std::lock_guard<std::mutex> lock(blockchainMutex);
                // check again under lock to prevent race between different handlers
                if (!syncing && blockchain) {
                    syncing = true;
                    syncPeerAddr = peerState.peer->GetRemoteAddress();

                    MessageGetBlocks getBlocks(blockchain->GetTip());
                    getBlocksMsg = Message(MAGIC_CUSTOM, CMD_GETBLOCKS, getBlocks.Serialize());
                    shouldSync = true;
                }
            }

            if (shouldSync) {
                peerState.peer->SendMessage(getBlocksMsg);
                std::cout << "[node] Sent getblocks to " << peerState.peer->GetRemoteAddress()
                          << std::endl;
            }
        }
    } else if (remoteVersion.GetStartHeight() < blockchainHeight) {
        std::cout << "[node] We have more blocks than " << peerState.peer->GetRemoteAddress()
                  << " (" << blockchainHeight << " vs their " << remoteVersion.GetStartHeight()
                  << ")" << std::endl;
        // peer will request blocks from us using getblocks
    } else {
        std::cout << "[node] Same height as " << peerState.peer->GetRemoteAddress() << std::endl;
    }
}

void Node::HandleVerack(PeerState& peerState) {
    peerState.handshakeComplete = true;
    std::cout << "[node] Handshake complete with " << peerState.peer->GetRemoteAddress()
              << std::endl;

    // we ask the peer for addresses it knows about
    try {
        peerState.peer->SendMessage(CreateGetAddrMessage());
        std::cout << "[node] Sent getaddr to " << peerState.peer->GetRemoteAddress() << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "[node] Failed to send getaddr to " << peerState.peer->GetRemoteAddress()
                  << ": " << e.what() << std::endl;
    }

    // we add the peer's listening address to our address book and gossip it
    NetAddr peerAddr = peerState.listenAddr;
    peerAddr.time = static_cast<uint32_t>(std::time(nullptr));

    // only add if the peer advertised a valid listening port
    // note: it's also checked in the addrmanager
    if (peerAddr.port != 0) {
        addrManager.Add(peerAddr, peerState.peer->GetRemoteAddress());
        GossipAddr(peerAddr, peerState.peer->GetRemoteAddress());
    }
}

void Node::HandlePing(PeerState& peerState, const std::vector<uint8_t>& payload) {
    MessagePing ping = MessagePing::Deserialize(payload);

    // immediately echo back the nonce in a pong
    Message pong = CreatePongMessage(ping.GetNonce());
    peerState.peer->SendMessage(pong);

    std::cout << "[node] Replied pong to " << peerState.peer->GetRemoteAddress() << std::endl;
}

void Node::HandlePong(PeerState& peerState, const std::vector<uint8_t>& payload) {
    MessagePong pong = MessagePong::Deserialize(payload);

    // signal the monitor thread that a pong was received
    {
        std::lock_guard<std::mutex> lock(peerState.pongMutex);
        peerState.pongNonce = pong.GetNonce();
        peerState.pongReceived = true;
    }
    peerState.pongCV.notify_one();
}

void Node::HandleInv(PeerState& peerState, const std::vector<uint8_t>& payload) {
    MessageInv inv = MessageInv::Deserialize(payload);

    std::cout << "[node] Received inv with " << +inv.GetCount() << " items from "
              << peerState.peer->GetRemoteAddress() << std::endl;

    // only request objects we don't already have
    std::vector<InvVector> toRequest;
    toRequest.reserve(inv.GetInventory().size());

    for (const auto& item : inv.GetInventory()) {
        // if item is a transaction, check if we already have it
        if (item.type == InvType::Tx) {
            std::string txid = ByteArrayToHexString(item.hash);
            // check if we already have it
            if (!mempool.Contains(txid)) {
                toRequest.push_back(item);
            } else {
                std::cout << "[node] Already have tx " << txid.substr(0, 16) << "..., skipping"
                          << std::endl;
            }
        }
        // if item is a block, add it to the request list without checking if we already have it
        else {
            toRequest.push_back(item);
        }
    }

    if (toRequest.empty()) {
        return;
    }

    MessageGetData getData(toRequest);
    Message msg(MAGIC_CUSTOM, CMD_GETDATA, getData.Serialize());
    peerState.peer->SendMessage(msg);

    std::cout << "[node] Sent getdata for " << +getData.GetCount() << " items to "
              << peerState.peer->GetRemoteAddress() << std::endl;
}

void Node::HandleGetBlocks(PeerState& peerState, const std::vector<uint8_t>& payload) {
    try {
        MessageGetBlocks getBlocks = MessageGetBlocks::Deserialize(payload);

        // gather hashes under lock
        std::vector<std::vector<uint8_t>> hashes;
        bool noCommonAncestor = false;
        {
            std::lock_guard<std::mutex> lock(blockchainMutex);
            if (!blockchain) {
                std::cerr << "[node] Cannot handle getblocks: no blockchain" << std::endl;
                return;
            }

            hashes = blockchain->GetBlockHashesAfter(getBlocks.GetTipHash());

            if (hashes.empty()) {
                if (getBlocks.GetTipHash() != blockchain->GetTip()) {
                    noCommonAncestor = true;
                }
            }
        }

        if (hashes.empty()) {
            if (noCommonAncestor) {
                std::string peerTip = ByteArrayToHexString(getBlocks.GetTipHash()).substr(0, 16);
                std::cerr << "[node] No common ancestor with " << peerState.peer->GetRemoteAddress()
                          << " (their tip: " << peerTip << "...)" << std::endl;
            } else {
                std::cout << "[node] Peer " << peerState.peer->GetRemoteAddress()
                          << " is already up to date" << std::endl;
            }
            return;
        }

        // build and send inventory outside the lock
        std::vector<InvVector> inventory;
        inventory.reserve(hashes.size());
        for (const auto& hash : hashes) {
            inventory.push_back({InvType::Block, hash});
        }

        MessageInv inv(inventory);
        Message msg(MAGIC_CUSTOM, CMD_INV, inv.Serialize());
        peerState.peer->SendMessage(msg);

        std::cout << "[node] Sent inv with " << hashes.size() << " block hashes to "
                  << peerState.peer->GetRemoteAddress() << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "[node] Failed to handle getblocks from " << peerState.peer->GetRemoteAddress()
                  << ": " << e.what() << std::endl;
    }
}

void Node::HandleGetData(PeerState& peerState, const std::vector<uint8_t>& payload) {
    try {
        MessageGetData getData = MessageGetData::Deserialize(payload);

        std::cout << "[node] Received getdata for " << +getData.GetCount() << " items from "
                  << peerState.peer->GetRemoteAddress() << std::endl;

        // separate requested items by type
        std::vector<std::vector<uint8_t>> blockHashes;
        std::vector<std::vector<uint8_t>> txHashes;

        for (const auto& inv : getData.GetInventory()) {
            if (inv.type == InvType::Block) {
                blockHashes.push_back(inv.hash);
            } else if (inv.type == InvType::Tx) {
                txHashes.push_back(inv.hash);
            }
        }

        // gather all requested blocks under one lock, send outside
        std::vector<Block> blocksToSend;
        {
            std::lock_guard<std::mutex> lock(blockchainMutex);
            if (blockchain) {
                blocksToSend.reserve(blockHashes.size());
                for (const auto& hash : blockHashes) {
                    try {
                        blocksToSend.push_back(blockchain->GetBlock(hash));
                    } catch (const std::exception&) {
                        std::cerr << "[node] Block not found: "
                                  << ByteArrayToHexString(hash).substr(0, 16) << "..." << std::endl;
                    }
                }
            }
        }

        for (const auto& block : blocksToSend) {
            Message msg(MAGIC_CUSTOM, CMD_BLOCK, block.Serialize());
            peerState.peer->SendMessage(msg);

            std::cout << "[node] Sent block " << ByteArrayToHexString(block.GetHash()).substr(0, 16)
                      << "... to " << peerState.peer->GetRemoteAddress() << std::endl;
        }

        // look up each transaction individually
        for (const auto& hash : txHashes) {
            std::string txid = ByteArrayToHexString(hash);
            auto tx = mempool.FindTransaction(txid);
            if (tx) {
                Message msg(MAGIC_CUSTOM, CMD_TX, tx->Serialize());
                peerState.peer->SendMessage(msg);

                std::cout << "[node] Sent tx " << txid.substr(0, 16) << "... to "
                          << peerState.peer->GetRemoteAddress() << std::endl;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[node] Failed to handle getdata from " << peerState.peer->GetRemoteAddress()
                  << ": " << e.what() << std::endl;
    }
}

void Node::HandleTx(PeerState& peerState, const std::vector<uint8_t>& payload) {
    try {
        Transaction tx = Transaction::Deserialize(payload);
        std::string txid = ByteArrayToHexString(tx.GetID());

        std::cout << "[node] Received transaction " << txid << " from "
                  << peerState.peer->GetRemoteAddress() << std::endl;

        // ignore transactions already in the mempool
        if (mempool.Contains(txid)) {
            std::cout << "[node] Already have tx " << txid.substr(0, 16) << "..., ignoring"
                      << std::endl;
            return;
        }

        // network validation: cheap structural check before touching the blockchain
        if (!VerifyTransaction(tx)) {
            std::cerr << "[node] Rejected malformed transaction " << txid << std::endl;
            return;
        }

        // consensus validation: full signature and structural verification against previous outputs
        double feeRate = 0.0;
        if (!tx.IsCoinbase()) {
            std::lock_guard<std::mutex> lock(blockchainMutex);
            if (!blockchain) {
                std::cerr << "[node] Rejected tx " << txid << ": no blockchain available"
                          << std::endl;
                return;
            }
            try {
                auto fee = blockchain->VerifyTransaction(&tx);
                if (!fee) {
                    Misbehave(peerState, 10, "invalid transaction " + txid);
                    return;
                }
                size_t txSize = tx.Serialize().size();
                feeRate =
                    txSize > 0 ? static_cast<double>(*fee) / static_cast<double>(txSize) : 0.0;
            } catch (const std::exception& e) {
                std::cerr << "[node] Rejected transaction " << txid << ": " << e.what()
                          << std::endl;
                return;
            }
        }

        if (feeRate < Policy::MIN_RELAY_FEE_RATE) {
            std::cerr << "[node] Rejected transaction " << txid << ": fee rate " << feeRate
                      << " < minimum " << Policy::MIN_RELAY_FEE_RATE << std::endl;
            return;
        }

        if (!mempool.AddTransaction(tx, feeRate)) {
            return;
        }
        minerCV.notify_one();

        // flood the inventory to all other peers
        RelayTransaction(tx, peerState.peer->GetRemoteAddress());
    } catch (const std::exception& e) {
        std::cerr << "[node] Failed to deserialize tx from " << peerState.peer->GetRemoteAddress()
                  << ": " << e.what() << std::endl;
    }
}

void Node::QueueInv(PeerState& peerState, const InvVector& inv) {
    std::lock_guard<std::mutex> lock(peerState.invMutex);
    peerState.pendingInv.push_back(inv);
}

void Node::RelayTransaction(const Transaction& tx, const std::string& sourcePeerAddr) {
    InvVector invVec{InvType::Tx, tx.GetID()};

    std::lock_guard<std::mutex> lock(peersMutex);
    for (const auto& peerState : peers) {
        if (!peerState->peer->IsConnected()) continue;
        if (!peerState->handshakeComplete) continue;
        if (peerState->peer->GetRemoteAddress() == sourcePeerAddr) continue;

        QueueInv(*peerState, invVec);
    }
}

void Node::RunInvFlushLoop(std::stop_token stoken) {
    while (!stoken.stop_requested()) {
        {
            std::unique_lock<std::mutex> lock(invFlushCVMtx);
            invFlushCV.wait_for(lock, std::chrono::milliseconds(INV_FLUSH_INTERVAL_MS),
                                [&] { return stoken.stop_requested(); });
        }

        if (stoken.stop_requested()) break;

        // take a snapshot of peers under peersMutex
        std::vector<std::shared_ptr<PeerState>> peersSnapshot;
        {
            std::lock_guard<std::mutex> lock(peersMutex);
            peersSnapshot = peers;
        }

        for (const auto& peerState : peersSnapshot) {
            if (!peerState->peer->IsConnected() || !peerState->handshakeComplete) continue;

            // drain the pending inv buffer
            std::vector<InvVector> batch;
            {
                std::lock_guard<std::mutex> lock(peerState->invMutex);
                if (peerState->pendingInv.empty()) continue;
                batch.swap(peerState->pendingInv);
            }

            // send in chunks of MAX_INV_BATCH_SIZE
            for (size_t i = 0; i < batch.size(); i += MAX_INV_BATCH_SIZE) {
                size_t end = std::min(i + MAX_INV_BATCH_SIZE, batch.size());
                std::vector<InvVector> chunk(batch.begin() + i, batch.begin() + end);

                MessageInv invMsg(chunk);
                Message msg(MAGIC_CUSTOM, CMD_INV, invMsg.Serialize());

                try {
                    peerState->peer->SendMessage(msg);
                } catch (const std::exception& e) {
                    std::cerr << "[node] Failed to flush inv batch to "
                              << peerState->peer->GetRemoteAddress() << ": " << e.what()
                              << std::endl;
                    break;
                }
            }
        }
    }
}

void Node::BroadcastTransaction(const Transaction& tx) {
    std::string txid = ByteArrayToHexString(tx.GetID());

    if (!VerifyTransaction(tx)) {
        std::cerr << "[node] BroadcastTransaction: rejected invalid transaction " << txid
                  << std::endl;
        return;
    }

    if (!mempool.Contains(txid)) {
        double feeRate = 0.0;
        if (!tx.IsCoinbase()) {
            if (!blockchain) {
                std::cerr << "[node] BroadcastTransaction: no blockchain available" << std::endl;
                return;
            }
            // serialize outside the lock
            size_t txSize = tx.Serialize().size();
            try {
                std::lock_guard<std::mutex> lock(blockchainMutex);
                auto fee = blockchain->VerifyTransaction(&tx);
                if (!fee) {
                    std::cerr << "[node] BroadcastTransaction: tx " << txid
                              << " failed verification" << std::endl;
                    return;
                }
                feeRate =
                    txSize > 0 ? static_cast<double>(*fee) / static_cast<double>(txSize) : 0.0;
            } catch (const std::exception& e) {
                std::cerr << "[node] BroadcastTransaction: verification error for " << txid << ": "
                          << e.what() << std::endl;
                return;
            }
        }
        if (!mempool.AddTransaction(tx, feeRate)) {
            return;
        }
        minerCV.notify_one();
    }

    // empty source
    RelayTransaction(tx, "");
}

void Node::HandleBlock(PeerState& peerState, const std::vector<uint8_t>& payload) {
    try {
        Block block = Block::Deserialize(payload);
        std::string blockHash = ByteArrayToHexString(block.GetHash());

        std::cout << "[node] Received block " << blockHash << " from "
                  << peerState.peer->GetRemoteAddress() << std::endl;

        // verify proof of work
        ProofOfWork pow(&block);
        if (!pow.Validate()) {
            Misbehave(peerState, 100, "invalid proof of work on block " + blockHash);
            return;
        }

        // check block size and structure
        if (!Block::CheckBlockSize(block, payload.size())) {
            Misbehave(peerState, 100, "block size/structure check failed: " + blockHash);
            return;
        }

        // persist block and check sync status under one lock
        {
            std::lock_guard<std::mutex> lock(blockchainMutex);
            if (!blockchain) {
                std::cerr << "[node] Cannot store block: no blockchain" << std::endl;
                return;
            }

            int32_t nextHeight = blockchain->GetChainHeight() + 1;

            // full verification with topological ordering
            int64_t totalFees = 0;
            std::map<std::string, Transaction> blockCtx;
            // "txid:vout" keys for double-spend detection
            std::set<std::string> spentInBlock;
            for (const auto& tx : block.GetTransactions()) {
                if (tx.IsCoinbase()) {
                    blockCtx[ByteArrayToHexString(tx.GetID())] = tx;
                    continue;
                }

                // we check for double-spends within this block
                for (const auto& vin : tx.GetVin()) {
                    std::string outpoint =
                        ByteArrayToHexString(vin.GetTxid()) + ":" + std::to_string(vin.GetVout());
                    if (!spentInBlock.insert(outpoint).second) {
                        Misbehave(peerState, 100,
                                  "double-spend in block " + blockHash + " on " + outpoint);
                        return;
                    }
                }

                try {
                    auto fee = blockchain->VerifyTransaction(&tx, blockCtx);
                    if (!fee) {
                        Misbehave(peerState, 100,
                                  "invalid tx " + ByteArrayToHexString(tx.GetID()) + " in block " +
                                      blockHash);
                        return;
                    }
                    // this overflow check is a necessary compiler builtin, in order to make sure
                    // transactions don't overflow
                    if (CheckedAdd(totalFees, *fee, totalFees)) {
                        Misbehave(peerState, 100, "fee overflow in block " + blockHash);
                        return;
                    }
                } catch (const std::exception& e) {
                    std::cerr << "[node] Rejected block " << blockHash
                              << ": tx verification failed: " << e.what() << std::endl;
                    return;
                }
                blockCtx[ByteArrayToHexString(tx.GetID())] = tx;
            }

            // validate coinbase reward
            int64_t maxCoinbase;
            if (CheckedAdd(Consensus::GetBlockSubsidy(nextHeight), totalFees, maxCoinbase)) {
                Misbehave(peerState, 100, "subsidy + fees overflow in block " + blockHash);
                return;
            }
            int64_t coinbaseValue = 0;
            for (const auto& out : block.GetTransactions()[0].GetVout()) {
                if (CheckedAdd(coinbaseValue, out.GetValue(), coinbaseValue)) {
                    Misbehave(peerState, 100, "coinbase value overflow in block " + blockHash);
                    return;
                }
            }
            if (coinbaseValue > maxCoinbase) {
                Misbehave(peerState, 100,
                          "coinbase value " + std::to_string(coinbaseValue) + " exceeds allowed " +
                              std::to_string(maxCoinbase) + " in block " + blockHash);
                return;
            }

            blockchain->AddBlock(block);

            // incrementally update the UTXO set per block
            UTXOSet utxoSet(blockchain.get());
            utxoSet.Update(block);

            // remove mined transactions from mempool
            mempool.RemoveBlockTransactions(block);

            blockchainHeight.store(blockchain->GetChainHeight());
            std::cout << "[node] Stored block " << blockHash.substr(0, 16)
                      << "... (height=" << blockchainHeight << ")" << std::endl;

            // check if sync is complete
            if (syncing && peerState.peer->GetRemoteAddress() == syncPeerAddr) {
                if (blockchainHeight >= peerState.remoteHeight) {
                    syncing = false;
                    syncPeerAddr.clear();
                    std::cout << "[node] Sync complete. Chain is up to date at height "
                              << blockchainHeight << std::endl;
                }
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "[node] Failed to process block from " << peerState.peer->GetRemoteAddress()
                  << ": " << e.what() << std::endl;
    }
}

void Node::DispatchMessage(PeerState& peerState, const Message& msg) {
    std::string cmd = msg.GetCommandString();

    if (cmd == CMD_VERSION) {
        HandleVersion(peerState, msg.GetPayload());
        return;
    } else if (cmd == CMD_VERACK) {
        HandleVerack(peerState);
        return;
    }

    // all other messages require a completed handshake
    if (!peerState.handshakeComplete) {
        Misbehave(peerState, 10, "message before handshake: " + cmd);
        return;
    }

    if (cmd == CMD_PING) {
        HandlePing(peerState, msg.GetPayload());
    } else if (cmd == CMD_PONG) {
        HandlePong(peerState, msg.GetPayload());
    } else if (cmd == CMD_INV) {
        HandleInv(peerState, msg.GetPayload());
    } else if (cmd == CMD_GETBLOCKS) {
        HandleGetBlocks(peerState, msg.GetPayload());
    } else if (cmd == CMD_GETDATA) {
        HandleGetData(peerState, msg.GetPayload());
    } else if (cmd == CMD_TX) {
        HandleTx(peerState, msg.GetPayload());
    } else if (cmd == CMD_BLOCK) {
        HandleBlock(peerState, msg.GetPayload());
    } else if (cmd == CMD_ADDR) {
        HandleAddr(peerState, msg.GetPayload());
    } else if (cmd == CMD_GETADDR) {
        HandleGetAddr(peerState);
    } else {
        std::cout << "[node] Unknown command '" << cmd << "' from "
                  << peerState.peer->GetRemoteAddress() << std::endl;
    }
}

void Node::MonitorPeer(std::shared_ptr<PeerState> peerState) {
    while (running && peerState->peer->IsConnected()) {
        // wait before first ping
        std::this_thread::sleep_for(std::chrono::seconds(PING_INTERVAL_SECS));

        if (!running || !peerState->peer->IsConnected()) {
            break;
        }

        // send ping with random nonce
        auto [pingMsg, nonce] = CreatePingMessage();

        try {
            peerState->peer->SendMessage(pingMsg);
        } catch (const std::exception& e) {
            std::cerr << "[node] Failed to send ping to " << peerState->peer->GetRemoteAddress()
                      << ": " << e.what() << std::endl;
            DisconnectPeer(peerState->peer->GetRemoteAddress());
            return;
        }

        std::cout << "[node] Sent ping to " << peerState->peer->GetRemoteAddress() << std::endl;

        // wait for pong with timeout
        {
            std::unique_lock<std::mutex> lock(peerState->pongMutex);
            peerState->pongReceived = false;

            bool received =
                peerState->pongCV.wait_for(lock, std::chrono::seconds(PING_TIMEOUT_SECS),
                                           [&peerState]() { return peerState->pongReceived; });

            if (!received) {
                std::cerr << "[node] Peer " << peerState->peer->GetRemoteAddress()
                          << " no pong reply for " << PING_TIMEOUT_SECS << "s -- disconnecting"
                          << std::endl;
                DisconnectPeer(peerState->peer->GetRemoteAddress());
                return;
            }

            // validate nonce matches
            if (peerState->pongNonce != nonce) {
                std::cerr << "[node] Nonce mismatch from " << peerState->peer->GetRemoteAddress()
                          << ": expected " << nonce << ", got " << peerState->pongNonce
                          << " -- disconnecting" << std::endl;
                DisconnectPeer(peerState->peer->GetRemoteAddress());
                return;
            }
        }

        std::cout << "[node] Got pong from " << peerState->peer->GetRemoteAddress() << std::endl;
    }
}

void Node::DisconnectPeer(const std::string& peerAddr) {
    std::cout << "[node] Disconnecting peer " << peerAddr << std::endl;

    // we find the peer under lock, then disconnect and notify outside the lock
    std::shared_ptr<PeerState> target;
    {
        std::lock_guard<std::mutex> lock(peersMutex);
        for (auto& peerState : peers) {
            if (peerState->peer->GetRemoteAddress() == peerAddr) {
                target = peerState;
                break;
            }
        }
    }

    if (target) {
        target->peer->Disconnect();
        {
            std::lock_guard<std::mutex> pongLock(target->pongMutex);
            target->pongReceived = true;
        }
        target->pongCV.notify_one();
    }
}

std::string Node::ExtractIP(const std::string& addr) {
    size_t colon = addr.rfind(':');
    return (colon != std::string::npos) ? addr.substr(0, colon) : addr;
}

void Node::Misbehave(PeerState& peerState, int32_t score, const std::string& reason) {
    peerState.misbehaviorScore += score;
    std::string peerAddr = peerState.peer->GetRemoteAddress();

    std::cerr << "[node] Misbehavior from " << peerAddr << " (+" << score
              << ", total=" << peerState.misbehaviorScore << "): " << reason << std::endl;

    if (peerState.misbehaviorScore >= BAN_SCORE_THRESHOLD) {
        std::string ip = ExtractIP(peerAddr);
        banManager.Ban(ip, reason);
        DisconnectPeer(peerAddr);
    }
}

void Node::CleanupDisconnectedPeers() {
    // collect disconnected peers under lock, then join their threads outside the lock
    std::vector<std::shared_ptr<PeerState>> toCleanup;

    {
        std::lock_guard<std::mutex> lock(peersMutex);
        auto it = peers.begin();
        while (it != peers.end()) {
            if (!(*it)->peer->IsConnected()) {
                toCleanup.push_back(*it);
                it = peers.erase(it);
            } else {
                ++it;
            }
        }
    }

    // join outside the lock
    for (auto& peerState : toCleanup) {
        if (peerState->readerThread.joinable()) {
            peerState->readerThread.join();
        }
        if (peerState->monitorThread.joinable()) {
            peerState->monitorThread.join();
        }
    }

    if (!toCleanup.empty()) {
        std::cout << "[node] Cleaned up " << toCleanup.size() << " disconnected peer(s)"
                  << std::endl;
    }
}

void Node::RunCleanupLoop(std::stop_token stoken) {
    std::stop_callback wake(stoken, [this] { cleanupCV.notify_all(); });
    while (!stoken.stop_requested()) {
        {
            std::unique_lock<std::mutex> lock(cleanupCVMtx);
            cleanupCV.wait_for(lock, std::chrono::seconds(30),
                               [&] { return stoken.stop_requested(); });
        }
        if (!stoken.stop_requested()) {
            CleanupDisconnectedPeers();
        }
    }
}

void Node::StartPeerLoop(std::shared_ptr<PeerState> peerState) {
    // the thread that reads messages
    peerState->readerThread = std::thread([this, peerState]() {
        try {
            while (running && peerState->peer->IsConnected()) {
                Message msg = peerState->peer->ReceiveMessage();

                // per-peer rate limiting
                auto now = std::chrono::steady_clock::now();
                if (now - peerState->msgWindowStart >= std::chrono::seconds(1)) {
                    peerState->msgCount = 0;
                    peerState->msgWindowStart = now;
                }
                if (++peerState->msgCount > MAX_PEER_MESSAGES_PER_SEC) {
                    Misbehave(*peerState, BAN_SCORE_THRESHOLD, "rate limit exceeded");
                    break;
                }

                DispatchMessage(*peerState, msg);
            }
        } catch (const std::exception& e) {
            if (running) {
                std::cerr << "[node] Peer " << peerState->peer->GetRemoteAddress()
                          << " disconnected: " << e.what() << std::endl;
            }
        }

        peerState->peer->Disconnect();

        // wake the monitor thread so it exits
        {
            std::lock_guard<std::mutex> lock(peerState->pongMutex);
            peerState->pongReceived = true;
        }
        peerState->pongCV.notify_one();
    });

    // the thread that monitors liveliness
    peerState->monitorThread = std::thread([this, peerState]() { MonitorPeer(peerState); });
}

void Node::ConnectToSeed(const std::string& seedIP, uint16_t seedPort) {
    try {
        auto peer = ConnectToPeer(seedIP, seedPort);

        auto peerState = std::make_shared<PeerState>(std::move(peer));
        peerState->isOutbound = true;

        // outbound connection
        SendVersion(*peerState);

        {
            std::lock_guard<std::mutex> lock(peersMutex);
            peers.push_back(peerState);
        }

        // start reading messages and monitoring this peer
        StartPeerLoop(peerState);

        // seed the address manager with this seed's address
        NetAddr seedAddr(NODE_NETWORK, seedIP, seedPort);
        seedAddr.time = static_cast<uint32_t>(std::time(nullptr));
        addrManager.Add(seedAddr, "seed");

    } catch (const std::exception& e) {
        std::cerr << "[node] Failed to connect to seed " << seedIP << ":" << seedPort << ": "
                  << e.what() << std::endl;
    }
}

void Node::MineBlock(const std::string& address) {
    if (syncing.load()) {
        throw std::runtime_error("Currently syncing, cannot mine");
    }

    // snapshot mempool sorted by descending fee rate
    auto sortedTxs = mempool.GetTransactionsSortedByFeeRate();

    // build the transaction list and read the current tip
    std::vector<Transaction> txs;
    std::vector<uint8_t> prevHash;
    {
        std::lock_guard<std::mutex> lock(blockchainMutex);
        if (!blockchain) throw std::runtime_error("No blockchain available for mining");

        prevHash = blockchain->GetTip();
        int32_t nextHeight = blockchain->GetChainHeight() + 1;
        int64_t subsidy = Consensus::GetBlockSubsidy(nextHeight);

        // estimate base block size using a placeholder coinbase
        Transaction placeholderCoinbase = Transaction::NewCoinbaseTX(address, nextHeight);
        // timestamp(8) + txcount(4) + prevHash(32) + hash(32) + nonce(4) +
        // the size of the coinbase transaction (4 bytes)
        uint32_t blockSize = 84 + 4 + static_cast<uint32_t>(placeholderCoinbase.Serialize().size());

        // select valid mempool transactions by fee rate, and stop at the block size limit
        int64_t totalFees = 0;
        for (const auto& tx : sortedTxs) {
            uint32_t txBytes = 4 + static_cast<uint32_t>(tx.Serialize().size());
            if (blockSize + txBytes > Policy::MAX_BLOCK_SIZE) {
                std::cout << "[miner] Block size limit reached, stopping tx selection" << std::endl;
                break;
            }
            if (txs.size() + 1 >= Policy::MAX_BLOCK_TXS) {
                std::cout << "[miner] Block tx count limit reached" << std::endl;
                break;
            }
            if (auto fee = blockchain->VerifyTransaction(&tx)) {
                txs.push_back(tx);
                totalFees += *fee;
                blockSize += txBytes;
            } else {
                std::cerr << "[miner] Dropping invalid tx "
                          << ByteArrayToHexString(tx.GetID()).substr(0, 16) << "..." << std::endl;
            }
        }

        // coinbase collects the halved subsidy plus all collected fees
        txs.insert(txs.begin(), Transaction::NewCoinbaseTX(address, nextHeight, totalFees));

        std::cout << "[miner] height=" << nextHeight << " subsidy=" << subsidy
                  << " fees=" << totalFees << " reward=" << (subsidy + totalFees) << std::endl;
    }

    // we determine difficulty for the next block
    int32_t nextBits;
    {
        std::lock_guard<std::mutex> lock(blockchainMutex);
        nextBits = blockchain->GetNextWorkRequired(blockchainHeight.load() + 1);
    }

    std::cout << "[miner] Starting PoW with " << (txs.size() - 1) << " mempool tx(s)..."
              << " (bits=" << nextBits << ")" << std::endl;

    // PoW is outside the lock so peers can still communicate
    Block minedBlock(txs, prevHash, nextBits);

    // persist, update UTXO, and clean mempool under the lock
    {
        std::lock_guard<std::mutex> lock(blockchainMutex);
        if (!blockchain) throw std::runtime_error("Blockchain unavailable after mining");

        blockchain->AddBlock(minedBlock);

        UTXOSet utxoSet(blockchain.get());
        utxoSet.Update(minedBlock);

        mempool.RemoveBlockTransactions(minedBlock);
        blockchainHeight.store(blockchain->GetChainHeight());
    }

    std::string hashStr = ByteArrayToHexString(minedBlock.GetHash());
    std::cout << "[miner] Mined block " << hashStr.substr(0, 16)
              << "... (height=" << blockchainHeight << ")" << std::endl;

    BroadcastBlock(minedBlock);
}

void Node::BroadcastBlock(const Block& block) {
    InvVector invVec{InvType::Block, block.GetHash()};
    MessageInv invMsg({invVec});
    Message msg(MAGIC_CUSTOM, CMD_INV, invMsg.Serialize());

    std::string hashStr = ByteArrayToHexString(block.GetHash());

    std::lock_guard<std::mutex> lock(peersMutex);
    for (const auto& peerState : peers) {
        if (!peerState->peer->IsConnected()) continue;
        if (!peerState->handshakeComplete) continue;

        try {
            peerState->peer->SendMessage(msg);
            std::cout << "[miner] Announced block " << hashStr.substr(0, 16) << "... to "
                      << peerState->peer->GetRemoteAddress() << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "[miner] Failed to announce block to "
                      << peerState->peer->GetRemoteAddress() << ": " << e.what() << std::endl;
        }
    }
}

void Node::RunMinerLoop(std::stop_token stoken) {
    std::cout << "[miner] Background mining thread started (reward → " << minerAddress << ")"
              << std::endl;

    // when stop is requested, we wake the condition variable
    std::stop_callback wake(stoken, [this] { minerCV.notify_all(); });

    while (!stoken.stop_requested()) {
        {
            std::unique_lock<std::mutex> lock(minerCVMtx);
            minerCV.wait_for(lock, std::chrono::seconds(MINER_CV_TIMEOUT_SECS),
                             [&] { return stoken.stop_requested() || mempool.GetCount() > 0; });
        }

        if (stoken.stop_requested()) break;
        if (mempool.GetCount() == 0) continue;

        try {
            std::cout << "[miner] " << mempool.GetCount() << " tx(s) pending, mining..."
                      << std::endl;
            MineBlock(minerAddress);
        } catch (const std::exception& e) {
            // chain may have moved during PoW, so we retry next cycle
            std::cerr << "[miner] Mining cycle error: " << e.what() << std::endl;
        }
    }

    std::cout << "[miner] Background mining thread stopped" << std::endl;
}

void Node::Start(const std::string& seedAddr, volatile sig_atomic_t* shutdownFlag) {
    server.Start();
    running = true;

    addrManager.SetSelfAddr(ip, port);
    addrManager.LoadFromFile();
    banManager.LoadFromFile();

    std::cout << "[node] Node started on " << ip << ":" << port << std::endl;
    std::cout << "[node] Blockchain height: " << blockchainHeight << std::endl;

    // start the JSON RPC server for query
    rpcServer.Start();

    // start background cleanup of disconnected peers
    cleanupThread = std::jthread([this](std::stop_token st) { RunCleanupLoop(st); });

    // start inv batching flush thread
    invFlushThread = std::jthread([this](std::stop_token st) { RunInvFlushLoop(st); });

    // start background outbound connection loop
    outboundThread = std::jthread([this](std::stop_token st) { RunOutboundLoop(st); });

    // start background miner if a reward address was configured
    if (!minerAddress.empty()) {
        minerThread = std::jthread([this](std::stop_token st) { RunMinerLoop(st); });
        std::cout << "[node] Background miner enabled (reward → " << minerAddress << ")"
                  << std::endl;
    }

    // outbound connection (connect to seed node if specified)
    if (!seedAddr.empty()) {
        size_t colonPos = seedAddr.find(':');
        if (colonPos == std::string::npos) {
            throw std::runtime_error("Invalid seed address format. Use IP:PORT");
        }

        std::string seedIP = seedAddr.substr(0, colonPos);
        uint16_t seedPort = static_cast<uint16_t>(std::stoi(seedAddr.substr(colonPos + 1)));

        ConnectToSeed(seedIP, seedPort);
    }

    // blocks until a peer connects, then spawns a handler thread
    while (running) {
        // check external shutdown flag (set by signal handler)
        if (shutdownFlag && *shutdownFlag) {
            break;
        }

        try {
            auto peer = server.AcceptConnection();
            if (!peer) {
                continue;
            }

            // reject banned IPs
            std::string peerIP = ExtractIP(peer->GetRemoteAddress());
            if (banManager.IsBanned(peerIP)) {
                std::cout << "[node] Rejected banned peer " << peer->GetRemoteAddress()
                          << std::endl;
                peer->Disconnect();
                continue;
            }

            {
                std::lock_guard<std::mutex> lock(peersMutex);
                if (peers.size() >= MAX_PEERS) {
                    std::cout << "[node] Max peers reached (" << MAX_PEERS
                              << "), rejecting connection from " << peer->GetRemoteAddress()
                              << std::endl;
                    peer->Disconnect();
                    continue;
                }
            }

            auto peerState = std::make_shared<PeerState>(std::move(peer));

            {
                std::lock_guard<std::mutex> lock(peersMutex);
                peers.push_back(peerState);
            }

            // inbound connection
            StartPeerLoop(peerState);

        } catch (const std::exception& e) {
            if (running) {
                std::cerr << "[node] Accept error: " << e.what() << std::endl;
            }
        }
    }
}

void Node::Stop() {
    running = false;
    server.Stop();
    rpcServer.Stop();

    // persist address book and ban list before shutting down
    addrManager.SaveToFile();
    banManager.SaveToFile();

    cleanupThread.request_stop();
    minerThread.request_stop();
    outboundThread.request_stop();
    invFlushThread.request_stop();
    invFlushCV.notify_all();
    if (cleanupThread.joinable()) cleanupThread.join();
    if (minerThread.joinable()) minerThread.join();
    if (outboundThread.joinable()) outboundThread.join();
    if (invFlushThread.joinable()) invFlushThread.join();

    // copy peers under lock, disconnect and wake all monitor threads
    std::vector<std::shared_ptr<PeerState>> peersSnapshot;
    {
        std::lock_guard<std::mutex> lock(peersMutex);
        peersSnapshot = peers;

        for (auto& peerState : peersSnapshot) {
            peerState->peer->Disconnect();

            // we wake the monitoring thread so it exits
            {
                std::lock_guard<std::mutex> pongLock(peerState->pongMutex);
                peerState->pongReceived = true;
            }
            peerState->pongCV.notify_one();
        }
    }

    // join all threads
    for (auto& peerState : peersSnapshot) {
        if (peerState->readerThread.joinable()) {
            peerState->readerThread.join();
        }
        if (peerState->monitorThread.joinable()) {
            peerState->monitorThread.join();
        }
    }

    {
        std::lock_guard<std::mutex> lock(peersMutex);
        peers.clear();
    }

    std::cout << "[node] Node stopped" << std::endl;
}

void Node::HandleAddr(PeerState& peerState, const std::vector<uint8_t>& payload) {
    try {
        MessageAddr addrMsg = MessageAddr::Deserialize(payload);

        std::cout << "[node] Received addr with " << addrMsg.GetCount() << " address(es) from "
                  << peerState.peer->GetRemoteAddress() << std::endl;

        if (addrMsg.GetCount() == 0) {
            return;
        }

        // add all received addresses to our address book
        addrManager.AddMultiple(addrMsg.GetAddresses(), peerState.peer->GetRemoteAddress());

        // if the addr message contains only 1-2 addresses, then it's a new peer
        // so we relay it's infor to 2 others to help it get known
        if (addrMsg.GetCount() <= 2) {
            for (const auto& addr : addrMsg.GetAddresses()) {
                GossipAddr(addr, peerState.peer->GetRemoteAddress());
            }
        }

        std::cout << "[node] Address book now has " << addrManager.Size() << " entries"
                  << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "[node] Failed to process addr from " << peerState.peer->GetRemoteAddress()
                  << ": " << e.what() << std::endl;
    }
}

void Node::HandleGetAddr(PeerState& peerState) {
    std::cout << "[node] Received getaddr from " << peerState.peer->GetRemoteAddress() << std::endl;

    // the peer that asked for my address book
    std::vector<NetAddr> addresses = addrManager.GetAddressesForGossip();

    if (addresses.empty()) {
        std::cout << "[node] No addresses to send to " << peerState.peer->GetRemoteAddress()
                  << std::endl;
        return;
    }

    MessageAddr addrMsg(addresses);
    Message msg(MAGIC_CUSTOM, CMD_ADDR, addrMsg.Serialize());

    try {
        peerState.peer->SendMessage(msg);
        std::cout << "[node] Sent addr with " << addresses.size() << " address(es) to "
                  << peerState.peer->GetRemoteAddress() << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "[node] Failed to send addr to " << peerState.peer->GetRemoteAddress() << ": "
                  << e.what() << std::endl;
    }
}

void Node::GossipAddr(const NetAddr& addr, const std::string& sourcePeerAddr) {
    MessageAddr addrMsg({addr});
    Message msg(MAGIC_CUSTOM, CMD_ADDR, addrMsg.Serialize());

    std::lock_guard<std::mutex> lock(peersMutex);

    // collect eligible peers, like connected, handshake complete, and not the source
    std::vector<std::shared_ptr<PeerState>> eligible;
    for (const auto& peerState : peers) {
        if (!peerState->peer->IsConnected()) continue;
        if (!peerState->handshakeComplete) continue;
        if (peerState->peer->GetRemoteAddress() == sourcePeerAddr) continue;
        eligible.push_back(peerState);
    }

    if (eligible.empty()) return;

    // relay to up to 2 randomly selected peers
    std::random_device rd;
    std::mt19937 gen(rd());
    std::shuffle(eligible.begin(), eligible.end(), gen);

    size_t relayCount = std::min(static_cast<size_t>(2), eligible.size());
    for (size_t i = 0; i < relayCount; i++) {
        try {
            eligible[i]->peer->SendMessage(msg);
        } catch (const std::exception& e) {
            std::cerr << "[node] Failed to gossip addr to " << eligible[i]->peer->GetRemoteAddress()
                      << ": " << e.what() << std::endl;
        }
    }
}

void Node::RunOutboundLoop(std::stop_token stoken) {
    std::cout << "[node] Outbound connection manager started (target=" << TARGET_OUTBOUND_PEERS
              << ")" << std::endl;

    std::stop_callback wake(stoken, [this] { outboundCV.notify_all(); });

    while (!stoken.stop_requested()) {
        // wait before checking
        {
            std::unique_lock<std::mutex> lock(outboundCVMtx);
            outboundCV.wait_for(lock, std::chrono::seconds(OUTBOUND_INTERVAL_SECS),
                                [&] { return stoken.stop_requested(); });
        }

        if (stoken.stop_requested()) break;

        size_t outbound = CountOutboundPeers();
        if (outbound >= TARGET_OUTBOUND_PEERS) {
            continue;
        }

        size_t needed = TARGET_OUTBOUND_PEERS - outbound;
        std::vector<std::string> connected = GetConnectedPeerAddrs();
        std::vector<NetAddr> candidates = addrManager.GetRandomAddresses(needed, connected);

        if (candidates.empty()) {
            continue;
        }

        for (const auto& candidate : candidates) {
            if (stoken.stop_requested()) break;

            // check we haven't hit the global peer limit
            {
                std::lock_guard<std::mutex> lock(peersMutex);
                if (peers.size() >= MAX_PEERS) break;
            }

            // extract IP and port from the NetAddr
            std::string candidateIP =
                std::to_string(candidate.ip[12]) + "." + std::to_string(candidate.ip[13]) + "." +
                std::to_string(candidate.ip[14]) + "." + std::to_string(candidate.ip[15]);
            uint16_t candidatePort = candidate.port;

            // skip banned IPs
            if (banManager.IsBanned(candidateIP)) continue;

            std::cout << "[node] Attempting outbound connection to " << candidateIP << ":"
                      << candidatePort << std::endl;

            try {
                auto peer = ConnectToPeer(candidateIP, candidatePort);
                auto peerState = std::make_shared<PeerState>(std::move(peer));
                peerState->isOutbound = true;

                SendVersion(*peerState);

                {
                    std::lock_guard<std::mutex> lock(peersMutex);
                    peers.push_back(peerState);
                }

                StartPeerLoop(peerState);

                // mark this address as good, because it was recently seen
                addrManager.MarkGood(candidateIP, candidatePort);

                std::cout << "[node] Outbound connection established to " << candidateIP << ":"
                          << candidatePort << std::endl;

            } catch (const std::exception& e) {
                std::cerr << "[node] Failed outbound connection to " << candidateIP << ":"
                          << candidatePort << ": " << e.what() << std::endl;

                // remove unreachable addresses from the book
                addrManager.Remove(candidateIP, candidatePort);
            }
        }
    }

    std::cout << "[node] Outbound connection manager stopped" << std::endl;
}

size_t Node::CountOutboundPeers() {
    std::lock_guard<std::mutex> lock(peersMutex);
    size_t count = 0;
    for (const auto& peerState : peers) {
        if (peerState->isOutbound && peerState->peer->IsConnected()) {
            count++;
        }
    }
    return count;
}

std::vector<std::string> Node::GetConnectedPeerAddrs() {
    std::lock_guard<std::mutex> lock(peersMutex);
    std::vector<std::string> result;
    result.reserve(peers.size());
    for (const auto& peerState : peers) {
        if (peerState->peer->IsConnected()) {
            result.push_back(peerState->peer->GetRemoteAddress());
        }
    }
    return result;
}