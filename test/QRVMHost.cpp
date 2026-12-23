/*
	This file is part of hyperion.

	hyperion is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	hyperion is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with hyperion.  If not, see <http://www.gnu.org/licenses/>.
*/
// SPDX-License-Identifier: GPL-3.0
/**
 * QRVM execution host, i.e. component that implements a simulated QRL blockchain
 * for testing purposes.
 */

#include <test/QRVMHost.h>

#include <test/qrvmc/loader.h>

#include <libqrvmasm/GasMeter.h>

#include <libhyputil/Exceptions.h>
#include <libhyputil/Assertions.h>
#include <libhyputil/Keccak256.h>
#include <libhyputil/Keccak512.h>
#include <libhyputil/picosha2.h>
#include <libhyputil/XmssVerify.h>

#include <mldsa_native.h>

#include <algorithm>
#include <array>
#include <limits>
#include <vector>

using namespace std;
using namespace hyperion;
using namespace hyperion::util;
using namespace hyperion::test;
using namespace qrvmc::literals;

qrvmc::VM& QRVMHost::getVM(string const& _path)
{
	static qrvmc::VM NullVM{nullptr};
	static map<string, unique_ptr<qrvmc::VM>> vms;
	if (vms.count(_path) == 0)
	{
		qrvmc_loader_error_code errorCode = {};
		auto vm = qrvmc::VM{qrvmc_load_and_configure(_path.c_str(), &errorCode)};
		if (vm && errorCode == QRVMC_LOADER_SUCCESS)
		{
			if (vm.get_capabilities() & (QRVMC_CAPABILITY_QRVM1))
				vms[_path] = make_unique<qrvmc::VM>(qrvmc::VM(std::move(vm)));
			else
				cerr << "VM loaded does not support QRVM1" << endl;
		}
		else
		{
			cerr << "Error loading VM from " << _path;
			if (char const* errorMsg = qrvmc_last_error_msg())
				cerr << ":" << endl << errorMsg;
			cerr << endl;
		}
	}

	if (vms.count(_path) > 0)
		return *vms[_path];

	return NullVM;
}

bool QRVMHost::checkVmPaths(vector<boost::filesystem::path> const& _vmPaths)
{
	bool qrvmVmFound = false;
	for (auto const& path: _vmPaths)
	{
		qrvmc::VM& vm = QRVMHost::getVM(path.string());
		if (!vm)
			continue;

		if (vm.has_capability(QRVMC_CAPABILITY_QRVM1))
		{
			if (qrvmVmFound)
				BOOST_THROW_EXCEPTION(runtime_error("Multiple qrvm1 qrvmc vms defined. Please only define one qrvm1 qrvmc vm."));
			qrvmVmFound = true;
		}
	}
	return qrvmVmFound;
}

QRVMHost::QRVMHost(langutil::QRVMVersion _qrvmVersion, qrvmc::VM& _vm):
	m_vm(_vm),
	m_qrvmVersion(_qrvmVersion)
{
	if (!m_vm)
	{
		cerr << "Unable to find qrvmone library" << endl;
		assertThrow(false, Exception, "");
	}

	if (_qrvmVersion == langutil::QRVMVersion::zond())
		m_qrvmRevision = QRVMC_ZOND;
	else
		assertThrow(false, Exception, "Unsupported QRVM version");

	// go-qrl's prevRandao is 64 bytes, so the value fills the word: SHA-512("prevrandao").
	tx_context.block_prev_randao = 0x1c10e5f40aa5f30044cc79345ec210639b5eeb322f5be3aa98fd9c943dd2423ac4aafb3441fbdf9e778316626b25eec7ec8c47b7838093a9bfb27936cfdbcddf_bytes64;
	tx_context.block_gas_limit = 20000000;
	tx_context.block_coinbase = "Q00000000000000000000000000000000000000000000000000000000000000000000000000000000000000007878787878787878787878787878787878787878"_address;
	tx_context.tx_gas_price = qrvmc::uint512be{3000000000};
	tx_context.tx_origin = "Q00000000000000000000000000000000000000000000000000000000000000000000000000000000000000009292929292929292929292929292929292929292"_address;
	// Mainnet according to EIP-155
	tx_context.chain_id = qrvmc::uint512be{1};
	// The minimum value of basefee
	tx_context.block_base_fee = qrvmc::bytes64{7};

	// Reserve space for recording calls.
	if (!recorded_calls.capacity())
		recorded_calls.reserve(max_recorded_calls);

	reset();
}

void QRVMHost::reset()
{
	accounts.clear();
	// Clear call records
	recorded_calls.clear();
	// Clear EIP-2929 account access indicator
	recorded_account_accesses.clear();

	// Mark all precompiled contracts as existing. Existing here means to have a balance (as per EIP-161).
	// NOTE: keep this in sync with `QRVMHost::call` below.
	//
	// A lot of precompile addresses had a balance before they became valid addresses for precompiles.
	// For example all the precompile addresses allocated in Byzantium had a 1 planck balance sent to them
	// roughly 22 days before the update went live.
	for (unsigned precompiledAddress = 1; precompiledAddress <= 8; ++precompiledAddress)
	{
		qrvmc::address address{precompiledAddress};
		// 1planck
		accounts[address].balance = qrvmc::uint512be{1};
		// Set according to EIP-1052. The code hash of an account without code is the Keccak-512
		// hash of the empty string, as in go-qrl.
		accounts[address].codehash = convertUintToQRVMC(h512::Arith(keccak512(bytes{})));
	}
}

void QRVMHost::newTransactionFrame()
{
	// Clear EIP-2929 account access indicator
	recorded_account_accesses.clear();

	for (auto& [address, account]: accounts)
	{
		// EIP-1153: transient storage does not outlive the transaction.
		account.transient_storage.clear();
		for (auto& [slot, value]: account.storage)
		{
			value.access_status = QRVMC_ACCESS_COLD; // Clear EIP-2929 storage access indicator
			value.original = value.current;			// Clear EIP-2200 dirty slot
		}
	}
}

void QRVMHost::transfer(qrvmc::MockedAccount& _sender, qrvmc::MockedAccount& _recipient, u512 const& _value) noexcept
{
	assertThrow(convertUintFromQRVMC(_sender.balance) >= _value, Exception, "Insufficient balance for transfer");
	_sender.balance = convertUintToQRVMC(convertUintFromQRVMC(_sender.balance) - _value);
	_recipient.balance = convertUintToQRVMC(convertUintFromQRVMC(_recipient.balance) + _value);
}

void QRVMHost::recordCalls(qrvmc_message const& _message) noexcept
{
	if (recorded_calls.size() < max_recorded_calls)
		recorded_calls.emplace_back(_message);
}

// NOTE: this is used for both internal and external calls.
// External calls are triggered from ExecutionFramework and contain only QRVMC_CREATE or QRVMC_CALL.
qrvmc::Result QRVMHost::call(qrvmc_message const& _message) noexcept
{
	recordCalls(_message);
	if (_message.recipient == "Q00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000001"_address)
		return precompileDepositRoot(_message);
	else if (_message.recipient == "Q00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000002"_address)
		return precompileSha256(_message);
	else if (_message.recipient == "Q00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000003"_address)
		return precompileMLDSA87Verify(_message);
	else if (_message.recipient == "Q00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000004"_address)
		return precompileIdentity(_message);
	else if (_message.recipient == "Q00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000005"_address)
		return precompileModExp(_message);
	else if (_message.recipient == "Q00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000007"_address)
		return precompileXmssVerify(_message);
	else if (_message.recipient == "Q00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000006"_address)
		return precompileShake256(_message, shake256ReturnsShortOutput);
	else if (_message.recipient == "Q00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000008"_address)
		return precompileSha512(_message);

	auto stateBackup = accounts;

	u512 value{convertUintFromQRVMC(_message.value)};
	auto& sender = accounts[_message.sender];

	qrvmc::bytes code;

	qrvmc_message message = _message;
	if (message.depth == 0)
	{
		message.gas -= message.kind == QRVMC_CREATE ? qrvmasm::GasCosts::txCreateGas : qrvmasm::GasCosts::txGas;
		for (size_t i = 0; i < message.input_size; ++i)
			message.gas -= message.input_data[i] == 0 ? qrvmasm::GasCosts::txDataZeroGas : qrvmasm::GasCosts::txDataNonZeroGas;
		if (message.gas < 0)
		{
			qrvmc::Result result;
			result.status_code = QRVMC_OUT_OF_GAS;
			accounts = stateBackup;
			return result;
		}
	}


	if (message.kind == QRVMC_CREATE)
	{
		bytes encodedNonce = toCompactBigEndian(sender.nonce);
		if (sender.nonce == 0 || sender.nonce >= 0x80)
			encodedNonce = bytes{static_cast<uint8_t>(0x80 + encodedNonce.size())} + encodedNonce;

		// RLP([sender64, nonce]): both the list and the 64-byte sender use long-form lengths.
		h512 createAddress = keccak512(
			asBytes("QRL-ADDR-v1") +
			bytes{0xf8, static_cast<uint8_t>(2 + AddressBytes + encodedNonce.size()), 0xb8, AddressBytes} +
			bytes(begin(message.sender.bytes), end(message.sender.bytes)) +
			encodedNonce
		);

		message.recipient = convertToQRVMC(createAddress);
	}
	else if (message.kind == QRVMC_CREATE2)
	{
		h512 createAddress = keccak512(
			asBytes("QRL-ADDR-v1") +
			bytes{0xff} +
			bytes(begin(message.sender.bytes), end(message.sender.bytes)) +
			bytes(begin(message.create2_salt.bytes), end(message.create2_salt.bytes)) +
			keccak512(bytes(message.input_data, message.input_data + message.input_size)).asBytes()
		);

		message.recipient = convertToQRVMC(createAddress);
	}

	if (message.kind == QRVMC_CREATE || message.kind == QRVMC_CREATE2)
	{
		if (value > convertUintFromQRVMC(sender.balance) || sender.nonce == numeric_limits<uint64_t>::max())
		{
			qrvmc::Result result;
			result.status_code = value > convertUintFromQRVMC(sender.balance) ? QRVMC_INSUFFICIENT_BALANCE : QRVMC_FAILURE;
			result.gas_left = message.gas;
			accounts = stateBackup;
			return result;
		}
		// Both creation opcodes consume the current nonce, even if initialization or collision checks fail.
		++sender.nonce;
		stateBackup[message.sender].nonce = sender.nonce;

		if (accounts.count(message.recipient) && (
			accounts[message.recipient].nonce > 0 ||
			!accounts[message.recipient].code.empty()
		))
		{
			qrvmc::Result result;
			result.status_code = QRVMC_OUT_OF_GAS;
			accounts = stateBackup;
			return result;
		}

		code = qrvmc::bytes(message.input_data, message.input_data + message.input_size);
	}
	else
		code = accounts[message.code_address].code;

	auto& destination = accounts[message.recipient];
	if (message.kind == QRVMC_CREATE || message.kind == QRVMC_CREATE2)
		destination.nonce = 1;

	if (value != 0 && message.kind != QRVMC_DELEGATECALL)
	{
		if (value > convertUintFromQRVMC(sender.balance))
		{
			qrvmc::Result result;
			result.status_code = QRVMC_INSUFFICIENT_BALANCE;
			accounts = stateBackup;
			return result;
		}
		transfer(sender, destination, value);
	}

	// Populate the access access list.
	// Note, this will also properly touch the created address.
	// TODO: support a user supplied access list too
	access_account(message.sender);
	access_account(message.recipient);
	// EIP-3651 rule
	access_account(tx_context.block_coinbase);

	if (message.kind == QRVMC_CREATE || message.kind == QRVMC_CREATE2)
	{
		message.input_data = nullptr;
		message.input_size = 0;
	}
	qrvmc::Result result = m_vm.execute(*this, m_qrvmRevision, message, code.data(), code.size());

	// The deposit is the price of storing the code, so only a creation that succeeds
	// pays it, as in go-qrl. One that reverts stores nothing: its output is revert data.
	if (
		(message.kind == QRVMC_CREATE || message.kind == QRVMC_CREATE2) &&
		result.status_code == QRVMC_SUCCESS
	)
	{
		result.gas_left -= static_cast<int64_t>(qrvmasm::GasCosts::createDataGas * result.output_size);
		if (result.gas_left < 0)
		{
			result.gas_left = 0;
			result.status_code = QRVMC_OUT_OF_GAS;
			// TODO clear some fields?
		}
		else
		{
			result.create_address = message.recipient;
			destination.code = qrvmc::bytes(result.output_data, result.output_data + result.output_size);
			// The code hash is a Keccak-512 hash, as in go-qrl, and fills the word.
			destination.codehash = convertUintToQRVMC(h512::Arith(
				keccak512(bytesConstRef{result.output_data, result.output_size})
			));
		}
	}

	if (result.status_code != QRVMC_SUCCESS)
		accounts = stateBackup;

	return result;
}

qrvmc::bytes64 QRVMHost::get_block_hash(int64_t _number) const noexcept
{
	int64_t const currentBlock = tx_context.block_number;
	if (_number < 0 || _number >= currentBlock || _number < currentBlock - 256)
		return {};
	return convertUintToQRVMC(h512::Arith(blockHash(_number)));
}

h512 QRVMHost::blockHash(int64_t _number)
{
	return h512(h512::Arith(h512(bytes(VMWordBytes, 0x37))) + _number);
}

h512 QRVMHost::convertFromQRVMC(qrvmc::address const& _addr)
{
	return h512(bytes(begin(_addr.bytes), end(_addr.bytes)));
}

qrvmc::address QRVMHost::convertToQRVMC(h512 const& _addr)
{
	qrvmc::address a;
	for (unsigned i = 0; i < AddressBytes; ++i)
		a.bytes[i] = _addr[i];
	return a;
}

h512 QRVMHost::convertFromQRVMC(qrvmc::bytes64 const& _data)
{
	return h512(bytes(begin(_data.bytes), end(_data.bytes)));
}

u512 QRVMHost::convertUintFromQRVMC(qrvmc::bytes64 const& _data)
{
	u512 result = 0;
	for (unsigned i = 0; i < 64; ++i)
		result = (result << 8) | _data.bytes[i];
	return result;
}

qrvmc::bytes64 QRVMHost::convertUintToQRVMC(u512 const& _value)
{
	qrvmc::bytes64 d{};
	bytes be = toBigEndian(_value);
	for (unsigned i = 0; i < 64; ++i)
		d.bytes[i] = be[i];
	return d;
}

namespace
{

/// @returns the SHA-512 hash (FIPS 180-4) of @a _data.
bytes sha512(bytes const& _data)
{
	static constexpr std::array<uint64_t, 80> roundConstants{{
		0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
		0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
		0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
		0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
		0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
		0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
		0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
		0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
		0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
		0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
		0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
		0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
		0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
		0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
		0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
		0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
		0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
		0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
		0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
		0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL
	}};
	auto rotateRight = [](uint64_t _value, unsigned _bits) { return (_value >> _bits) | (_value << (64 - _bits)); };

	// Padding: a one bit, zeros up to 112 bytes modulo 128, and the length in bits as 128 bits.
	bytes message = _data;
	message.push_back(0x80);
	while (message.size() % 128 != 112)
		message.push_back(0);
	uint64_t const bitLength = static_cast<uint64_t>(_data.size()) * 8;
	uint64_t const bitLengthHigh = static_cast<uint64_t>(_data.size()) >> 61;
	for (int shift = 56; shift >= 0; shift -= 8)
		message.push_back(static_cast<uint8_t>(bitLengthHigh >> shift));
	for (int shift = 56; shift >= 0; shift -= 8)
		message.push_back(static_cast<uint8_t>(bitLength >> shift));

	std::array<uint64_t, 8> state{{
		0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
		0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL
	}};
	for (size_t block = 0; block < message.size(); block += 128)
	{
		std::array<uint64_t, 80> w{};
		for (size_t i = 0; i < 16; ++i)
			for (size_t j = 0; j < 8; ++j)
				w[i] = (w[i] << 8) | message[block + i * 8 + j];
		for (size_t i = 16; i < 80; ++i)
		{
			uint64_t const s0 = rotateRight(w[i - 15], 1) ^ rotateRight(w[i - 15], 8) ^ (w[i - 15] >> 7);
			uint64_t const s1 = rotateRight(w[i - 2], 19) ^ rotateRight(w[i - 2], 61) ^ (w[i - 2] >> 6);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		std::array<uint64_t, 8> v = state;
		for (size_t i = 0; i < 80; ++i)
		{
			uint64_t const s1 = rotateRight(v[4], 14) ^ rotateRight(v[4], 18) ^ rotateRight(v[4], 41);
			uint64_t const choice = (v[4] & v[5]) ^ (~v[4] & v[6]);
			uint64_t const t1 = v[7] + s1 + choice + roundConstants[i] + w[i];
			uint64_t const s0 = rotateRight(v[0], 28) ^ rotateRight(v[0], 34) ^ rotateRight(v[0], 39);
			uint64_t const majority = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
			uint64_t const t2 = s0 + majority;
			v = {{t1 + t2, v[0], v[1], v[2], v[3] + t1, v[4], v[5], v[6]}};
		}
		for (size_t i = 0; i < 8; ++i)
			state[i] += v[i];
	}

	bytes hash;
	for (uint64_t word: state)
		for (int shift = 56; shift >= 0; shift -= 8)
			hash.push_back(static_cast<uint8_t>(word >> shift));
	return hash;
}

/// SSZ merkleization helpers for the depositroot precompile (mirrors the
/// beacon chain's DepositData hash tree root, see go-qrl core/vm/contracts.go).
/// The beacon chain hashes with SHA-512 over 64-byte chunks.
size_t constexpr sszChunkSize = 64;

bytes sszHashPair(bytes const& _left, bytes const& _right)
{
	bytes joined = _left;
	joined += _right;
	return sha512(joined);
}

/// Splits @a _data into 64-byte chunks (zero-padding the last one), pads the
/// chunk list with zero chunks up to @a _limit leaves and merkleizes it.
bytes sszMerkleize(bytes const& _data, size_t _limit)
{
	std::vector<bytes> nodes;
	for (size_t i = 0; i < _data.size(); i += sszChunkSize)
	{
		bytes chunk(_data.begin() + static_cast<ptrdiff_t>(i), _data.begin() + static_cast<ptrdiff_t>(std::min(i + sszChunkSize, _data.size())));
		chunk.resize(sszChunkSize, 0);
		nodes.emplace_back(std::move(chunk));
	}
	size_t leaves = 1;
	while (leaves < _limit)
		leaves *= 2;
	while (nodes.size() < leaves)
		nodes.emplace_back(bytes(sszChunkSize, 0));
	while (nodes.size() > 1)
	{
		std::vector<bytes> next;
		for (size_t i = 0; i < nodes.size(); i += 2)
			next.emplace_back(sszHashPair(nodes[i], nodes[i + 1]));
		nodes = std::move(next);
	}
	return nodes.front();
}

}

qrvmc::Result QRVMHost::precompileDepositRoot(qrvmc_message const& _message) noexcept
{
	// Input: DepositData fields concatenated without padding, in SSZ order:
	//   pubkey(2592) || withdrawal_recipient(64) || amount(8, little-endian) ||
	//   randao_commitment(64) || signature(4627)
	// Output: the 64-byte SSZ hash tree root of the DepositData container, as
	// returned by go-qrl (like sha512). Gas: flat 18000 (go-qrl DepositrootGas).
	// go-qrl reads each field with getData, which pads input that is too short with zero bytes and
	// ignores input past the last field, so the call never fails on the input's length.
	size_t constexpr pubkeyLength = 2592;
	size_t constexpr withdrawalRecipientLength = 64;
	size_t constexpr amountLength = 8;
	size_t constexpr randaoCommitmentLength = 64;
	size_t constexpr signatureLength = 4627;
	size_t constexpr inputLength = pubkeyLength + withdrawalRecipientLength + amountLength + randaoCommitmentLength + signatureLength;

	bytes input(_message.input_data, _message.input_data + std::min(_message.input_size, inputLength));
	input.resize(inputLength, 0);
	auto field = [&](size_t _offset, size_t _length) {
		return bytes(input.begin() + static_cast<ptrdiff_t>(_offset), input.begin() + static_cast<ptrdiff_t>(_offset + _length));
	};
	size_t offset = 0;
	bytes const pubkey = field(offset, pubkeyLength);
	offset += pubkeyLength;
	bytes const withdrawalRecipient = field(offset, withdrawalRecipientLength);
	offset += withdrawalRecipientLength;
	bytes const amount = field(offset, amountLength);
	offset += amountLength;
	bytes const randaoCommitment = field(offset, randaoCommitmentLength);
	offset += randaoCommitmentLength;
	bytes const signature = field(offset, signatureLength);

	// Field roots: fixed-size byte vectors are merkleized over ceil(len / 64)
	// chunks; uint64 is a single chunk.
	auto chunks = [](size_t _length) { return (_length + sszChunkSize - 1) / sszChunkSize; };
	bytes fieldRoots;
	fieldRoots += sszMerkleize(pubkey, chunks(pubkeyLength));
	fieldRoots += sszMerkleize(withdrawalRecipient, chunks(withdrawalRecipientLength));
	fieldRoots += sszMerkleize(amount, 1);
	fieldRoots += sszMerkleize(randaoCommitment, chunks(randaoCommitmentLength));
	fieldRoots += sszMerkleize(signature, chunks(signatureLength));

	// static data so that we do not need a release routine...
	bytes static root;
	root = sszMerkleize(fieldRoots, 5);

	int64_t constexpr gas_cost = 18000;
	return resultWithGas(_message.gas, gas_cost, root);
}

qrvmc::Result QRVMHost::precompileXmssVerify(qrvmc_message const& _message) noexcept
{
	// Input: uint32 message_length (big-endian) || message || signature || extended_pk (67 bytes)
	// Output: like the other go-qrl verification precompiles, one 64-byte word (VMWordBytes)
	// holding 1 if the XMSS signature verifies with the semantics of qrllib's
	// XmssBase::verify (WOTS+ w = 16), and empty output otherwise. Malformed input yields
	// the empty (false) output instead of a failure, just like qrllib returns false.
	bytesConstRef const input(_message.input_data, _message.input_size);

	// Gas: the go-qrl xmssVerify precompile prices every internal hash invocation like a
	// sha256 precompile call over its at most 160-byte (three 64-byte words) input, i.e.
	// 60 + 3 * 12 = 96 gas, for the worst-case number of invocations: WOTS+ 67 chains *
	// 15 steps * 3 hashes, L-tree 66 nodes * 4 hashes, authentication path height * 4
	// hashes, plus one H_msg whose input is 128 bytes of key material followed by the
	// message. The height is taken from the key descriptor (maximum height if it is
	// malformed) and the message length from the prefix, capped by the input supplied.
	// Must match go-qrl core/vm xmssVerify.RequiredGas.
	unsigned height = xmssMaxHeight;
	if (input.size() >= xmssExtendedPublicKeySize)
	{
		unsigned const descriptorHeight = static_cast<unsigned>(input[input.size() - xmssExtendedPublicKeySize + 1] & 0x0f) << 1;
		if (descriptorHeight >= xmssMinHeight && descriptorHeight <= xmssMaxHeight)
			height = descriptorHeight;
	}
	int64_t messageLength = 0;
	if (input.size() >= xmssVerifyMessageLengthPrefixSize)
		messageLength = std::min<int64_t>(
			(static_cast<int64_t>(input[0]) << 24) |
			(static_cast<int64_t>(input[1]) << 16) |
			(static_cast<int64_t>(input[2]) << 8) |
			static_cast<int64_t>(input[3]),
			static_cast<int64_t>(input.size() - xmssVerifyMessageLengthPrefixSize)
		);
	int64_t constexpr gasPerHash = 60 + 12 * 3;
	int64_t const hashInvocations = 67 * 15 * 3 + 66 * 4 + 4 * static_cast<int64_t>(height);
	int64_t const gas_cost = gasPerHash * hashInvocations + 60 + 12 * ((128 + messageLength + 63) / 64);

	// static data so that we do not need a release routine...
	bytes static output;
	output.clear();
	if (xmssVerifyPrecompileInput(input))
	{
		output = bytes(64, 0);
		output[63] = 1;
	}
	return resultWithGas(_message.gas, gas_cost, output);
}

qrvmc::Result QRVMHost::precompileSha256(qrvmc_message const& _message) noexcept
{
	// static data so that we do not need a release routine...
	bytes static hash;
	bytes const rawHash = picosha2::hash256(bytes(
		_message.input_data,
		_message.input_data + _message.input_size
	));
	hash = rawHash;

	// Base 60 gas + 12 gas / 64-byte VM word.
	int64_t gas_cost = 60 + 12 * ((static_cast<int64_t>(_message.input_size) + 63) / 64);

	return resultWithGas(_message.gas, gas_cost, hash);
}

qrvmc::Result QRVMHost::precompileSha512(qrvmc_message const& _message) noexcept
{
	// Base 60 gas + 12 gas / 64-byte VM word.
	int64_t const gas_cost = 60 + 12 * ((static_cast<int64_t>(_message.input_size) + 63) / 64);
	if (_message.gas < gas_cost)
		return resultWithGas(_message.gas, gas_cost, {});

	// static data so that we do not need a release routine...
	bytes static hash;
	hash = sha512(bytes(_message.input_data, _message.input_data + _message.input_size));

	return resultWithGas(_message.gas, gas_cost, hash);
}

qrvmc::Result QRVMHost::precompileShake256(qrvmc_message const& _message, bool _shortOutput) noexcept
{
	// Base 240 gas + 48 gas / 64-byte VM word.
	int64_t const gas_cost = 240 + 48 * ((static_cast<int64_t>(_message.input_size) + 63) / 64);
	if (_message.gas < gas_cost)
		return resultWithGas(_message.gas, gas_cost, {});

	bytes static const shortOutput(63, 0);
	if (_shortOutput)
		return resultWithGas(_message.gas, gas_cost, shortOutput);

	bytes static hash;
	hash = shake256(bytesConstRef(_message.input_data, _message.input_size), 64);

	return resultWithGas(_message.gas, gas_cost, hash);
}

qrvmc::Result QRVMHost::precompileIdentity(qrvmc_message const& _message) noexcept
{
	// static data so that we do not need a release routine...
	bytes static data;
	data = bytes(_message.input_data, _message.input_data + _message.input_size);

	// Base 15 gas + 3 gas / 64-byte VM word.
	int64_t gas_cost = 15 + 3 * ((static_cast<int64_t>(_message.input_size) + 63) / 64);

	return resultWithGas(_message.gas, gas_cost, data);
}

qrvmc::Result QRVMHost::precompileModExp(qrvmc_message const& _message) noexcept
{
	// Mirrors go-qrl's bigModExp, which is EIP-198 with the length limit of EIP-7823 and the gas
	// of EIP-7883. The input is
	//   base_length(32) || exponent_length(32) || modulus_length(32) || base || exponent || modulus,
	// with 32-byte big-endian length fields as on Ethereum. Missing input bytes read as zero.
	bytesConstRef const input(_message.input_data, _message.input_size);
	// go-qrl's getData: the bytes [_start, _start + _size) of @a _data, padded with zeros.
	auto getData = [](bytesConstRef _data, size_t _start, size_t _size) {
		bytes result(_size, 0);
		if (_start < _data.size())
		{
			size_t const available = std::min(_size, _data.size() - _start);
			std::copy_n(_data.begin() + static_cast<ptrdiff_t>(_start), available, result.begin());
		}
		return result;
	};
	auto toBigint = [](bytes const& _bytes) { return fromBigEndian<bigint>(_bytes); };

	bigint const baseLength = toBigint(getData(input, 0, 32));
	bigint const exponentLength = toBigint(getData(input, 32, 32));
	bigint const modulusLength = toBigint(getData(input, 64, 32));
	bytesConstRef const operands = input.size() > 96 ? input.cropped(96) : bytesConstRef{};

	// Gas, as in go-qrl's bigModExp.RequiredGas.
	bigint exponentHead = 0;
	if (bigint(operands.size()) > baseLength)
		exponentHead = toBigint(getData(
			operands,
			static_cast<size_t>(baseLength),
			exponentLength > 32 ? 32 : static_cast<size_t>(exponentLength)
		));
	bigint adjustedExponentLength = 0;
	if (exponentLength > 32)
		adjustedExponentLength = 16 * (exponentLength - 32);
	if (exponentHead > 0)
		adjustedExponentLength += boost::multiprecision::msb(exponentHead);
	bigint const maxLength = std::max(modulusLength, baseLength);
	bigint multiplicationComplexity = 16;
	if (maxLength > 32)
	{
		bigint const words = (maxLength + 7) / 8;
		multiplicationComplexity = 2 * words * words;
	}
	bigint gas = multiplicationComplexity * std::max(adjustedExponentLength, bigint(1));
	gas = std::max(gas, bigint(500));
	// The price may exceed any gas a message can carry, so it cannot go through resultWithGas.
	if (gas > bigint(_message.gas))
		return qrvmc::Result{QRVMC_OUT_OF_GAS};
	int64_t const gasCost = static_cast<int64_t>(gas);

	// Output, as in go-qrl's bigModExp.Run. A length above 1024 bytes makes the call fail, which
	// consumes all of its gas. go-qrl checks this after it has charged the gas, and before
	// anything else, so the limit also applies when the base and modulus lengths are zero.
	if (baseLength > 1024 || exponentLength > 1024 || modulusLength > 1024)
		return resultWithFailure();
	// go-qrl returns empty output for zero base and modulus lengths before it reads the exponent,
	// so the exponent does not matter then.
	bytes static output;
	output.clear();
	if (baseLength == 0 && modulusLength == 0)
		return resultWithGas(_message.gas, gasCost, output);
	size_t const baseSize = static_cast<size_t>(baseLength);
	size_t const exponentSize = static_cast<size_t>(exponentLength);
	size_t const modulusSize = static_cast<size_t>(modulusLength);
	bigint const base = toBigint(getData(operands, 0, baseSize));
	bigint const exponent = toBigint(getData(operands, baseSize, exponentSize));
	bigint const modulus = toBigint(getData(operands, baseSize + exponentSize, modulusSize));

	output.assign(modulusSize, 0);
	if (modulus != 0)
	{
		// Evaluate powm before reducing again: with older Boost, such as 1.74, powm returns an
		// expression template that cannot be an operand of %. The extra reduction keeps
		// x ** 0 mod 1 at zero, whatever the Boost version.
		bigint value = boost::multiprecision::powm(base, exponent, modulus);
		value %= modulus;
		bytes const valueBytes = toCompactBigEndian(value);
		std::copy(valueBytes.begin(), valueBytes.end(), output.end() - static_cast<ptrdiff_t>(valueBytes.size()));
	}
	return resultWithGas(_message.gas, gasCost, output);
}

qrvmc::Result QRVMHost::precompileMLDSA87Verify(qrvmc_message const& _message) noexcept
{
	// Match go-qrl's slot 3 verifier (pure ML-DSA-87 with the digest as the message):
	//   digest(64) || publicKey(2592) || signature(4627) || uint8(contextLength) || context
	size_t constexpr publicKeySize = MLDSA_PUBLICKEYBYTES(87);
	size_t constexpr signatureSize = MLDSA_BYTES(87);
	size_t constexpr publicKeyOffset = 64;
	size_t constexpr signatureOffset = publicKeyOffset + publicKeySize;
	size_t constexpr contextLengthOffset = signatureOffset + signatureSize;
	size_t constexpr contextOffset = contextLengthOffset + 1;
	int64_t constexpr gas_cost = 125000;
	// static data so that we do not need a release routine...
	bytes static const noData;
	bytes static const successWord = [] { bytes word(64, 0); word.back() = 1; return word; }();
	if (_message.gas < gas_cost)
		return resultWithGas(_message.gas, gas_cost, noData);

	uint8_t const* input = _message.input_data;
	size_t const inputSize = _message.input_size;
	if (inputSize < contextOffset || inputSize - contextOffset != input[contextLengthOffset])
		return resultWithGas(_message.gas, gas_cost, noData);

	// go-qrllib v0.10.0 ParsePublicKey rejects weak keys before FIPS 204 verification.
	// See https://github.com/theQRL/go-qrllib/blob/v0.10.0/crypto/ml_dsa_87/validate.go.
	// After rho (32 bytes), t1 packs four little-endian 10-bit coefficients per five
	// bytes. At least 76 must be in [96, 415] or [608, 927], matching ValidatePublicKey.
	unsigned largeCoefficients = 0;
	for (size_t i = 32; i < publicKeySize; i += 5)
	{
		uint64_t packed = 0;
		for (size_t j = 0; j < 5; ++j)
			packed |= uint64_t(input[publicKeyOffset + i + j]) << (8 * j);
		for (unsigned j = 0; j < 4; ++j)
		{
			unsigned const coefficient = static_cast<unsigned>((packed >> (10 * j)) & 1023);
			if ((coefficient >= 96 && coefficient <= 415) || (coefficient >= 608 && coefficient <= 927))
				++largeCoefficients;
		}
	}
	if (largeCoefficients < 76)
		return resultWithGas(_message.gas, gas_cost, noData);

	bool const valid = hyperion_mldsa87_verify(
		input + signatureOffset, input, publicKeyOffset,
		input + contextOffset, inputSize - contextOffset, input + publicKeyOffset
	) == 0;
	return resultWithGas(_message.gas, gas_cost, valid ? successWord : noData);
}

qrvmc::Result QRVMHost::precompileGeneric(
	qrvmc_message const& _message,
	map<bytes, QRVMPrecompileOutput> const& _inOut) noexcept
{
	bytes input(_message.input_data, _message.input_data + _message.input_size);
	if (_inOut.count(input))
	{
		auto const& ret = _inOut.at(input);
		return resultWithGas(_message.gas, ret.gas_used, ret.output);
	}
	else
		return resultWithFailure();
}

qrvmc::Result QRVMHost::resultWithFailure() noexcept
{
	qrvmc::Result result;
	result.status_code = QRVMC_FAILURE;
	return result;
}

qrvmc::Result QRVMHost::resultWithGas(
	int64_t gas_limit,
	int64_t gas_required,
	bytes const& _data
) noexcept
{
	qrvmc::Result result;
	if (gas_limit < gas_required)
	{
		result.status_code = QRVMC_OUT_OF_GAS;
		result.gas_left = 0;
	}
	else
	{
		result.status_code = QRVMC_SUCCESS;
		result.gas_left = gas_limit - gas_required;
	}
	result.output_data = _data.empty() ? nullptr : _data.data();
	result.output_size = _data.size();
	return result;
}

StorageMap const& QRVMHost::get_address_storage(qrvmc::address const& _addr)
{
	assertThrow(account_exists(_addr), Exception, "Account does not exist.");
	return accounts[_addr].storage;
}

string QRVMHostPrinter::state()
{
	// Print state and execution trace.
	if (m_host.account_exists(m_account))
	{
		storage();
		balance();
	}

	callRecords();
	return m_stateStream.str();
}

void QRVMHostPrinter::storage()
{
	for (auto const& [slot, value]: m_host.get_address_storage(m_account))
		if (m_host.get_storage(m_account, slot))
			m_stateStream << "  "
				<< m_host.convertFromQRVMC(slot)
				<< ": "
				<< m_host.convertFromQRVMC(value.current)
				<< endl;
}

void QRVMHostPrinter::balance()
{
	m_stateStream << "BALANCE "
		<< m_host.convertFromQRVMC(m_host.get_balance(m_account))
		<< endl;
}

void QRVMHostPrinter::callRecords()
{
	static auto constexpr callKind = [](qrvmc_call_kind _kind) -> string
	{
		switch (_kind)
		{
			case qrvmc_call_kind::QRVMC_CALL:
				return "CALL";
			case qrvmc_call_kind::QRVMC_DELEGATECALL:
				return "DELEGATECALL";
			case qrvmc_call_kind::QRVMC_CREATE:
				return "CREATE";
			case qrvmc_call_kind::QRVMC_CREATE2:
				return "CREATE2";
			default:
				assertThrow(false, Exception, "Invalid call kind.");
		}
	};

	for (auto const& record: m_host.recorded_calls)
		m_stateStream << callKind(record.kind)
			<< " VALUE "
			<< m_host.convertFromQRVMC(record.value)
			<< endl;
}
