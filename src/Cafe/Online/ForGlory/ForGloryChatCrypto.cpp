// SPDX-License-Identifier: GPL-2.0-or-later

#include "Cafe/Online/ForGlory/ForGloryChatCrypto.h"

#include <algorithm>
#include <cstring>
#include <random>

#include <monocypher-ed25519.h>
#include <monocypher.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#else
#include <fstream>
#endif

namespace ForGloryOnline::ChatCrypto
{
namespace
{
	void FillCsprng(uint8_t* out, size_t len)
	{
		if (!out || len == 0u)
			return;
#ifdef _WIN32
		if (BCryptGenRandom(nullptr, out, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0)
			return;
#elif defined(__APPLE__)
		::arc4random_buf(out, len);
		return;
#else
		std::ifstream urandom("/dev/urandom", std::ios::binary);
		if (urandom && urandom.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(len)))
			return;
#endif
		std::random_device rd;
		for (size_t i = 0; i < len; ++i)
			out[i] = static_cast<uint8_t>(rd() & 0xFFu);
	}

	void Append(std::vector<uint8_t>& out, std::string_view s)
	{
		out.insert(out.end(), s.begin(), s.end());
	}

	void Append(std::vector<uint8_t>& out, std::span<const uint8_t> bytes)
	{
		out.insert(out.end(), bytes.begin(), bytes.end());
	}

	void AppendU64Le(std::vector<uint8_t>& out, uint64_t v)
	{
		for (int i = 0; i < 8; ++i)
			out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
	}
} // namespace

Identity::Identity(const Key32& seed)
{
	Key32 copy = seed; // crypto_ed25519_key_pair wipes the seed buffer passed to it.
	crypto_ed25519_key_pair(m_secret.data(), m_public.data(), copy.data());
	Wipe(copy.data(), copy.size());
}

Identity::~Identity()
{
	Wipe(m_secret.data(), m_secret.size());
}

Sig64 Identity::Sign(std::span<const uint8_t> message) const
{
	Sig64 sig{};
	crypto_ed25519_sign(sig.data(), m_secret.data(), message.data(), message.size());
	return sig;
}

bool Verify(const Key32& publicKey, const Sig64& signature, std::span<const uint8_t> message)
{
	return crypto_ed25519_check(signature.data(), publicKey.data(), message.data(), message.size()) == 0;
}

GroupKey GroupKeyFromSecret(const Key32& secret)
{
	GroupKey k{};
	k.secret = secret;
	crypto_x25519_public_key(k.publicKey.data(), k.secret.data());
	return k;
}

Key32 RandomKey32()
{
	Key32 k{};
	FillCsprng(k.data(), k.size());
	return k;
}

GroupKey NewGroupKey()
{
	Key32 secret = RandomKey32();
	GroupKey k = GroupKeyFromSecret(secret);
	Wipe(secret.data(), secret.size());
	return k;
}

Nonce24 RandomNonce()
{
	Nonce24 n{};
	FillCsprng(n.data(), n.size());
	return n;
}

std::vector<uint8_t> KxSigMessage(std::string_view group, const Key32& kx)
{
	std::vector<uint8_t> m;
	m.reserve(kKxLabel.size() + 1u + group.size() + 1u + kx.size());
	Append(m, kKxLabel);
	m.push_back(0u);
	Append(m, group);
	m.push_back(0u);
	Append(m, kx);
	return m;
}

std::optional<Key32> PairKey(const GroupKey& own, const Key32& theirs, std::string_view group)
{
	Key32 shared{};
	crypto_x25519(shared.data(), own.secret.data(), theirs.data());
	const bool allZero = std::all_of(shared.begin(), shared.end(), [](uint8_t b) { return b == 0u; });
	if (allZero)
		return std::nullopt;

	const bool ownFirst = std::lexicographical_compare(
		own.publicKey.begin(), own.publicKey.end(), theirs.begin(), theirs.end());
	const Key32& lo = ownFirst ? own.publicKey : theirs;
	const Key32& hi = ownFirst ? theirs : own.publicKey;

	std::vector<uint8_t> m;
	m.reserve(kKeyLabel.size() + 1u + group.size() + 1u + 96u);
	Append(m, kKeyLabel);
	m.push_back(0u);
	Append(m, group);
	m.push_back(0u);
	Append(m, shared);
	Append(m, lo);
	Append(m, hi);

	Key32 key{};
	crypto_blake2b(key.data(), key.size(), m.data(), m.size());
	Wipe(shared.data(), shared.size());
	Wipe(m.data(), m.size());
	return key;
}

std::vector<uint8_t> MessageSigMessage(std::string_view group, std::string_view from,
                                       uint64_t seq, std::string_view text)
{
	std::vector<uint8_t> m;
	m.reserve(kMsgLabel.size() + 1u + group.size() + 1u + from.size() + 1u + 8u + text.size());
	Append(m, kMsgLabel);
	m.push_back(0u);
	Append(m, group);
	m.push_back(0u);
	Append(m, from);
	m.push_back(0u);
	AppendU64Le(m, seq);
	Append(m, text);
	return m;
}

std::vector<uint8_t> AssociatedData(std::string_view group, std::string_view from,
                                    std::string_view to)
{
	std::vector<uint8_t> m;
	m.reserve(kBoxLabel.size() + 1u + group.size() + 1u + from.size() + 1u + to.size());
	Append(m, kBoxLabel);
	m.push_back(0u);
	Append(m, group);
	m.push_back(0u);
	Append(m, from);
	m.push_back(0u);
	Append(m, to);
	return m;
}

std::vector<uint8_t> EncodePlaintext(uint64_t seq, const Sig64& signature, std::string_view text)
{
	std::vector<uint8_t> p;
	p.reserve(kPlaintextHeaderBytes + text.size());
	p.push_back(kPlaintextVersion);
	AppendU64Le(p, seq);
	Append(p, signature);
	Append(p, text);
	return p;
}

std::optional<Plaintext> DecodePlaintext(std::span<const uint8_t> plaintext)
{
	if (plaintext.size() <= kPlaintextHeaderBytes ||
	    plaintext.size() > kPlaintextHeaderBytes + kMaxTextBytes ||
	    plaintext[0] != kPlaintextVersion)
	{
		return std::nullopt;
	}
	Plaintext p{};
	for (int i = 0; i < 8; ++i)
		p.seq |= static_cast<uint64_t>(plaintext[1 + i]) << (8 * i);
	std::copy_n(plaintext.begin() + 9, 64, p.signature.begin());
	p.text.assign(reinterpret_cast<const char*>(plaintext.data() + kPlaintextHeaderBytes),
	              plaintext.size() - kPlaintextHeaderBytes);
	return p;
}

std::vector<uint8_t> Seal(const Key32& key, const Nonce24& nonce,
                          std::span<const uint8_t> associatedData,
                          std::span<const uint8_t> plaintext)
{
	std::vector<uint8_t> box(kBoxOverheadBytes + plaintext.size());
	std::copy(nonce.begin(), nonce.end(), box.begin());
	crypto_aead_lock(box.data() + kBoxOverheadBytes, box.data() + 24, key.data(), nonce.data(),
	                 associatedData.data(), associatedData.size(),
	                 plaintext.data(), plaintext.size());
	return box;
}

std::optional<std::vector<uint8_t>> Open(const Key32& key,
                                         std::span<const uint8_t> associatedData,
                                         std::span<const uint8_t> box)
{
	if (box.size() <= kBoxOverheadBytes || box.size() > kMaxBoxBytes)
		return std::nullopt;
	std::vector<uint8_t> plain(box.size() - kBoxOverheadBytes);
	if (crypto_aead_unlock(plain.data(), box.data() + 24, key.data(), box.data(),
	                       associatedData.data(), associatedData.size(),
	                       box.data() + kBoxOverheadBytes, plain.size()) != 0)
	{
		Wipe(plain.data(), plain.size());
		return std::nullopt;
	}
	return plain;
}

std::string ToHex(std::span<const uint8_t> bytes)
{
	static constexpr char kDigits[] = "0123456789abcdef";
	std::string s;
	s.reserve(bytes.size() * 2u);
	for (const uint8_t b : bytes)
	{
		s.push_back(kDigits[b >> 4]);
		s.push_back(kDigits[b & 0x0Fu]);
	}
	return s;
}

std::optional<std::vector<uint8_t>> FromHex(std::string_view hex, size_t maxBytes)
{
	if (hex.size() % 2u != 0u || (hex.size() / 2u) > maxBytes)
		return std::nullopt;
	const auto nibble = [](char c) -> int {
		if (c >= '0' && c <= '9')
			return c - '0';
		if (c >= 'a' && c <= 'f')
			return c - 'a' + 10;
		if (c >= 'A' && c <= 'F')
			return c - 'A' + 10;
		return -1;
	};
	std::vector<uint8_t> out(hex.size() / 2u);
	for (size_t i = 0; i < out.size(); ++i)
	{
		const int hi = nibble(hex[2u * i]);
		const int lo = nibble(hex[2u * i + 1u]);
		if (hi < 0 || lo < 0)
			return std::nullopt;
		out[i] = static_cast<uint8_t>((hi << 4) | lo);
	}
	return out;
}

void Wipe(void* data, size_t size) noexcept
{
	if (data && size > 0u)
		crypto_wipe(data, size);
}
} // namespace ForGloryOnline::ChatCrypto
