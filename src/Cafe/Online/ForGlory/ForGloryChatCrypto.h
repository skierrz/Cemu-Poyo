// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// BrawlOnline-parity invisible E2EE chat cryptography on Monocypher 4:
//   - Ed25519 identity key pair & deterministic RFC 8032 signatures
//   - X25519 ephemeral per-group key agreement
//   - BLAKE2b-256 pairwise key derivation
//   - XChaCha20-Poly1305 AEAD boxes laid out as nonce(24) || mac(16) || ciphertext
//
// Matches server/crates/common/src/chat.rs and app/src/social/crypto.ts 100% byte-for-byte
// using domain labels "sm4shnet-chat-{kx,key,msg,box}-v1".

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ForGloryOnline::ChatCrypto
{
	using Key32 = std::array<uint8_t, 32>;
	using Sig64 = std::array<uint8_t, 64>;
	using Nonce24 = std::array<uint8_t, 24>;

	inline constexpr size_t kMaxTextBytes = 300u;
	inline constexpr size_t kMaxBoxBytes = 512u;
	inline constexpr uint8_t kPlaintextVersion = 1u;
	inline constexpr size_t kPlaintextHeaderBytes = 1u + 8u + 64u; // version, seq, sig
	inline constexpr size_t kBoxOverheadBytes = 24u + 16u;         // nonce, mac
	inline constexpr size_t kMinBoxBytes = kBoxOverheadBytes + kPlaintextHeaderBytes + 1u; // 114B

	inline constexpr std::string_view kKxLabel = "sm4shnet-chat-kx-v1";
	inline constexpr std::string_view kKeyLabel = "sm4shnet-chat-key-v1";
	inline constexpr std::string_view kMsgLabel = "sm4shnet-chat-msg-v1";
	inline constexpr std::string_view kBoxLabel = "sm4shnet-chat-box-v1";

	class Identity
	{
	public:
		explicit Identity(const Key32& seed);
		~Identity();
		Identity(const Identity&) = delete;
		Identity& operator=(const Identity&) = delete;

		const Key32& PublicKey() const noexcept { return m_public; }
		Sig64 Sign(std::span<const uint8_t> message) const;

	private:
		std::array<uint8_t, 64> m_secret{}; // Monocypher layout: seed || public_key
		Key32 m_public{};
	};

	bool Verify(const Key32& publicKey, const Sig64& signature, std::span<const uint8_t> message);

	struct GroupKey
	{
		Key32 secret{};
		Key32 publicKey{};
	};

	GroupKey GroupKeyFromSecret(const Key32& secret);
	GroupKey NewGroupKey();
	Key32 RandomKey32();
	Nonce24 RandomNonce();

	// "sm4shnet-chat-kx-v1" || 0x00 || group || 0x00 || kx
	std::vector<uint8_t> KxSigMessage(std::string_view group, const Key32& kx);

	// BLAKE2b-256("sm4shnet-chat-key-v1" || 0x00 || group || 0x00 || X25519(own, theirs) || lo || hi)
	// Returns nullopt if X25519 produces an all-zero shared secret (low-order public key).
	std::optional<Key32> PairKey(const GroupKey& own, const Key32& theirs, std::string_view group);

	// "sm4shnet-chat-msg-v1" || 0x00 || group || 0x00 || from || 0x00 || u64le(seq) || text
	std::vector<uint8_t> MessageSigMessage(std::string_view group, std::string_view from,
	                                       uint64_t seq, std::string_view text);

	// "sm4shnet-chat-box-v1" || 0x00 || group || 0x00 || from || 0x00 || to
	std::vector<uint8_t> AssociatedData(std::string_view group, std::string_view from,
	                                    std::string_view to);

	std::vector<uint8_t> EncodePlaintext(uint64_t seq, const Sig64& signature, std::string_view text);

	struct Plaintext
	{
		uint64_t seq = 0;
		Sig64 signature{};
		std::string text; // raw UTF-8 bytes prior to display cleaning
	};

	// Returns nullopt unless version == 1 and text length is in 1..kMaxTextBytes.
	std::optional<Plaintext> DecodePlaintext(std::span<const uint8_t> plaintext);

	// Produces nonce(24) || mac(16) || ciphertext.
	std::vector<uint8_t> Seal(const Key32& key, const Nonce24& nonce,
	                          std::span<const uint8_t> associatedData,
	                          std::span<const uint8_t> plaintext);

	// Authenticates and decrypts a sealed box; returns nullopt on bad length or tag mismatch.
	std::optional<std::vector<uint8_t>> Open(const Key32& key,
	                                         std::span<const uint8_t> associatedData,
	                                         std::span<const uint8_t> box);

	std::string ToHex(std::span<const uint8_t> bytes);
	std::optional<std::vector<uint8_t>> FromHex(std::string_view hex, size_t maxBytes);

	template <size_t N>
	std::optional<std::array<uint8_t, N>> FromHexFixed(std::string_view hex)
	{
		if (hex.size() != 2u * N)
			return std::nullopt;
		const auto v = FromHex(hex, N);
		if (!v || v->size() != N)
			return std::nullopt;
		std::array<uint8_t, N> out{};
		std::copy(v->begin(), v->end(), out.begin());
		return out;
	}

	void Wipe(void* data, size_t size) noexcept;
} // namespace ForGloryOnline::ChatCrypto
