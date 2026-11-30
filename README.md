# blockchain_cpp

A Bitcoin-style cryptocurrency node written from scratch in C++20.

## Features

- Proof-of-work mining with difficulty retargeting every 2016 blocks
- UTXO transaction model with fees, halving and coinbase maturity
- P2P networking over TCP: handshake, block and transaction relay, peer discovery, peer banning
- Mempool with a minimum fee rate and size limits
- Merkle proofs for light client (SPV) verification
- Wallets with Base58 addresses and passphrase encryption
- LevelDB storage for blocks and the UTXO set
- JSON-RPC server and a standalone RPC client

## Build

Linux, with CMake, OpenSSL 3, LevelDB and nlohmann/json.

```sh
sudo apt install build-essential cmake libssl-dev libleveldb-dev nlohmann-json3-dev
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

## Usage

Run either binary with no arguments to list every command.

## License

MIT
