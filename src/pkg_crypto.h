// pkg_crypto.h - self-contained crypto module for PS5 DEBUG package outer-PFS decryption.
//
// Implements the "Encryption model (AES-XTS) and key derivation" described in
// docs/specs/ps5-pkg-spec.md section 5.4, for the debug-package path only
// (signed byte 0x00). Retail packages are out of scope: their image key comes from
// the console entitlement path and is not derivable from public inputs.
//
// Everything is built on Windows CNG (bcrypt.h, link with -lbcrypt):
//   * SHA3-256   via BCRYPT_SHA3_256_ALG_HANDLE / BCryptHash
//   * HMAC-SHA256 via BCRYPT_HMAC_SHA256_ALG_HANDLE / BCryptCreateHash+HashData+FinishHash
//   * AES-128-ECB single-block primitive via BCRYPT_AES_ALGORITHM + ChainingModeECB
//   * AES-128-XTS decryption over 4 KiB sectors, implemented as a manual XTS loop
//     (GF(2^128) multiply-by-alpha, reduction poly 0x87) on top of the ECB primitive,
//     matching LibProsperoPkg's XtsBlockTransform and Packwright's Ps5PfsCrypto.
//
// Key ladder (EKPFS -> XTS tweak/data keys) follows Packwright.Pkg Crypto.cs and
// Packwright.Core Ps5PfsCrypto.cs:
//   EKPFS  = H( H(index_be32) || H(content_id padded to 48 with NUL) || passcode )
//   base   = newCrypt ? HMAC-SHA256(EKPFS, seed) : EKPFS
//   encKey = HMAC-SHA256(base, index_le32 || seed)          // index = 1
//   tweakKey = encKey[0:16];  dataKey = encKey[16:32]
//
// The reader is expected to try BOTH newCrypt schemes ({0x2000000000000000, 0}) and
// BOTH SHA-256/SHA-3 EKPFS candidates: call DeriveEkpfs + DeriveXtsKeys for each of the
// four combinations and validate the result (e.g. decrypt a known block and check for a
// PFS superblock / filesystem signature). For PS5 finalized debug packages the winning
// combination is SHA-3 EKPFS + newCrypt=true (verified against a real package).
//
// This header is header-only: include it in exactly one translation unit.

#pragma once

// bcrypt.h is guarded by WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_DESKTOP), which
// requires _WIN32_WINNT >= 0x0A00, and the SHA3-256 / HMAC-SHA256 algorithm handles
// are gated behind NTDDI_VERSION >= NTDDI_WIN11_ZN (0x0A00000E). Define both if the
// compiler didn't already, then pull in the Win32 base types and CNG. Windows-only.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A00000E // NTDDI_WIN11_ZN — needed for the SHA3 handles
#endif
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <cstring>
#endif

// NT_SUCCESS is not pulled in by windows.h/bcrypt.h on all toolchains; define it if absent.
#ifndef NT_SUCCESS
#define NT_SUCCESS(status) (((NTSTATUS)(status)) >= 0)
#endif

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace pkgcrypto
{

// ---- status helpers --------------------------------------------------------------------

#ifdef _WIN32

// CNG NTSTATUS: NT_SUCCESS(status) is the standard check. Exposed for callers that want
// to inspect failures; the functions below all return bool.
inline bool ok(NTSTATUS s) { return NT_SUCCESS(s); }

// ---- 1. SHA3-256 (CNG) ------------------------------------------------------------------

inline bool Sha3_256(const uint8_t* data, size_t len, std::array<uint8_t, 32>& out)
{
    NTSTATUS s = ::BCryptHash(BCRYPT_SHA3_256_ALG_HANDLE, nullptr, 0,
                              const_cast<PUCHAR>(data), static_cast<ULONG>(len),
                              out.data(), static_cast<ULONG>(out.size()));
    return NT_SUCCESS(s);
}

inline bool Sha3_256(const void* data, size_t len, std::array<uint8_t, 32>& out)
{
    return Sha3_256(static_cast<const uint8_t*>(data), len, out);
}

inline bool Sha3_256(const std::vector<uint8_t>& data, std::array<uint8_t, 32>& out)
{
    return Sha3_256(data.data(), data.size(), out);
}

// ---- 2. HMAC-SHA256 (CNG) ----------------------------------------------------------------

inline bool HmacSha256(const uint8_t* key, size_t keyLen,
                       const uint8_t* data, size_t dataLen,
                       std::array<uint8_t, 32>& out)
{
    BCRYPT_HASH_HANDLE h = nullptr;
    if (!NT_SUCCESS(::BCryptCreateHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, &h, nullptr, 0,
                                       const_cast<PUCHAR>(key), static_cast<ULONG>(keyLen), 0)))
        return false;
    bool okPath = true;
    do
    {
        if (!NT_SUCCESS(::BCryptHashData(h, const_cast<PUCHAR>(data), static_cast<ULONG>(dataLen), 0)))
        {
            okPath = false;
            break;
        }
        if (!NT_SUCCESS(::BCryptFinishHash(h, out.data(), static_cast<ULONG>(out.size()), 0)))
        {
            okPath = false;
            break;
        }
    } while (false);
    ::BCryptDestroyHash(h);
    return okPath;
}

inline bool HmacSha256(const std::vector<uint8_t>& key,
                       const std::vector<uint8_t>& data,
                       std::array<uint8_t, 32>& out)
{
    return HmacSha256(key.data(), key.size(), data.data(), data.size(), out);
}

// ---- 3. AES-128-ECB single-block primitive (CNG) -----------------------------------------
//
// One 16-byte block, no padding, no chaining. This is the primitive the manual XTS
// transform is built on. Key is 16 bytes (AES-128).

class AesEcb
{
public:
    AesEcb() = default;
    ~AesEcb() { Close(); }

    AesEcb(const AesEcb&) = delete;
    AesEcb& operator=(const AesEcb&) = delete;

    bool Open(const uint8_t* key16)
    {
        Close();
        NTSTATUS s = ::BCryptOpenAlgorithmProvider(&alg_, BCRYPT_AES_ALGORITHM, nullptr, 0);
        if (!NT_SUCCESS(s))
            return false;
        // Force ECB chaining mode before importing the key.
        const wchar_t ecbMode[] = BCRYPT_CHAIN_MODE_ECB;
        ::BCryptSetProperty(alg_, BCRYPT_CHAINING_MODE,
                            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(ecbMode)),
                            static_cast<ULONG>((sizeof(ecbMode) / sizeof(wchar_t)) * sizeof(wchar_t)), 0);
        s = ::BCryptGenerateSymmetricKey(alg_, &key_, nullptr, 0,
                                         const_cast<PUCHAR>(key16), 16, 0);
        if (!NT_SUCCESS(s))
        {
            Close();
            return false;
        }
        return true;
    }

    void Close()
    {
        if (key_) { ::BCryptDestroyKey(key_); key_ = nullptr; }
        if (alg_) { ::BCryptCloseAlgorithmProvider(alg_, 0); alg_ = nullptr; }
    }

    bool IsOpen() const { return key_ != nullptr; }

    // Encrypt one 16-byte block (ECB, no padding). in/out may be distinct buffers.
    bool EncryptBlock(const uint8_t in[16], uint8_t out[16]) const
    {
        ULONG written = 0;
        NTSTATUS s = ::BCryptEncrypt(key_, const_cast<PUCHAR>(in), 16, nullptr, nullptr, 0,
                                     out, 16, &written, 0);
        return NT_SUCCESS(s) && written == 16;
    }

    // Decrypt one 16-byte block (ECB, no padding).
    bool DecryptBlock(const uint8_t in[16], uint8_t out[16]) const
    {
        ULONG written = 0;
        NTSTATUS s = ::BCryptDecrypt(key_, const_cast<PUCHAR>(in), 16, nullptr, nullptr, 0,
                                     out, 16, &written, 0);
        return NT_SUCCESS(s) && written == 16;
    }

private:
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_KEY_HANDLE key_ = nullptr;
};

// Convenience: encrypt one block with a raw 16-byte key (opens/closes a provider).
inline bool AesEcbEncryptBlock(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    AesEcb aes;
    if (!aes.Open(key))
        return false;
    return aes.EncryptBlock(in, out);
}

#else

// ---- POSIX: OpenSSL backends with identical signatures -------------------------

inline bool Sha3_256(const uint8_t* data, size_t len, std::array<uint8_t, 32>& out)
{
    const EVP_MD* md = EVP_md5_sha1() ? EVP_get_digestbyname("SHA3-256") : nullptr;
    if (!md)
        return false;
    unsigned int outLen = 0;
    if (EVP_Digest(data, len, out.data(), &outLen, md, nullptr) != 1)
        return false;
    return outLen == out.size();
}

inline bool Sha3_256(const void* data, size_t len, std::array<uint8_t, 32>& out)
{
    return Sha3_256(static_cast<const uint8_t*>(data), len, out);
}

inline bool Sha3_256(const std::vector<uint8_t>& data, std::array<uint8_t, 32>& out)
{
    return Sha3_256(data.data(), data.size(), out);
}

inline bool HmacSha256(const uint8_t* key, size_t keyLen,
                       const uint8_t* data, size_t dataLen,
                       std::array<uint8_t, 32>& out)
{
    unsigned int outLen = 0;
    const unsigned char* r = HMAC(EVP_sha256(), key, (int)keyLen, data, dataLen,
                                  out.data(), &outLen);
    return r != nullptr && outLen == out.size();
}

inline bool HmacSha256(const std::vector<uint8_t>& key,
                       const std::vector<uint8_t>& data,
                       std::array<uint8_t, 32>& out)
{
    return HmacSha256(key.data(), key.size(), data.data(), data.size(), out);
}

class AesEcb
{
public:
    AesEcb() = default;
    ~AesEcb() = default;
    AesEcb(const AesEcb&) = delete;
    AesEcb& operator=(const AesEcb&) = delete;

    bool Open(const uint8_t* key16)
    {
        key_ = *reinterpret_cast<const std::array<uint8_t, 16>*>(key16);
        open_ = true;
        return true;
    }

    void Close() { open_ = false; }

    bool IsOpen() const { return open_; }

    bool EncryptBlock(const uint8_t in[16], uint8_t out[16]) const
    {
        return Block(in, out, 1);
    }

    bool DecryptBlock(const uint8_t in[16], uint8_t out[16]) const
    {
        return Block(in, out, 0);
    }

private:
    bool Block(const uint8_t in[16], uint8_t out[16], int enc) const
    {
        if (!open_)
            return false;
        EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
        if (!c)
            return false;
        const EVP_CIPHER* ci = EVP_get_cipherbyname("AES-128-ECB");
        bool ok = ci && EVP_CipherInit_ex(c, ci, nullptr, key_.data(), nullptr, enc) == 1;
        ok = ok && EVP_CIPHER_CTX_set_padding(c, 0) == 1;
        int outLen = 0;
        ok = ok && EVP_CipherUpdate(c, out, &outLen, in, 16) == 1 && outLen == 16;
        EVP_CIPHER_CTX_free(c);
        return ok;
    }

    std::array<uint8_t, 16> key_{};
    bool open_ = false;
};



#endif

// ---- 1b. SHA-256 (CNG on Win, OpenSSL on POSIX) ------------------------------------
inline bool Sha256Raw(const uint8_t* data, size_t len, std::array<uint8_t, 32>& out)
{
#ifdef _WIN32
	NTSTATUS s = ::BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
	                          const_cast<PUCHAR>(data), static_cast<ULONG>(len),
	                          out.data(), 32);
	return NT_SUCCESS(s);
#else
	const EVP_MD* md = EVP_get_digestbyname("SHA256");
	if (!md)
		return false;
	unsigned int outLen = 0;
	if (EVP_Digest(data, len, out.data(), &outLen, md, nullptr) != 1)
		return false;
	return outLen == 32;
#endif
}

#ifdef _WIN32
#else
inline bool AesEcbEncryptBlock(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	AesEcb aes;
	if (!aes.Open(key))
		return false;
	return aes.EncryptBlock(in, out);
}
#endif

// ---- 4. AES-128-XTS decryption over 4 KiB sectors ----------------------------------------
//
// Standard XTS-AES-128: tweak = sector number (little-endian in the low 8 bytes, high
// 8 bytes zero), multiplied by alpha in GF(2^128) with reduction polynomial 0x87.
// Per 16-byte data block: xor tweak, AES-encrypt with dataKey, xor tweak.
//
// PS5 outer PFS uses the "signed-sector" variant (Packwright OuterXtsReader /
// Ps5PfsCrypto): metadata blocks use tweak = blockIndex | 0x800000000000, data blocks
// use the plain block index. The superblock (block 0) stays plaintext and is never
// decrypted.

namespace detail
{

// GF(2^128) multiply-by-alpha: left-shift the 16-byte big-endian value by one bit,
// reducing with the XTS polynomial 0x87 when the top bit overflows. Matches the
// reference implementations byte-for-byte.
inline void MultiplyTweakByAlpha(uint8_t tweak[16])
{
    int carry = 0;
    for (int k = 0; k < 16; ++k)
    {
        int next = tweak[k] >> 7;
        tweak[k] = static_cast<uint8_t>((tweak[k] << 1) | carry);
        carry = next;
    }
    if (carry != 0)
        tweak[0] ^= 0x87;
}

// Build the initial tweak for a sector: sector number little-endian in bytes 0..7,
// bytes 8..15 zero. Returns the tweak ready to be encrypted with the tweak key.
inline void MakeTweak(uint64_t sectorNum, uint8_t tweak[16])
{
    for (int i = 0; i < 16; ++i)
        tweak[i] = 0;
    for (int i = 0; i < 8; ++i)
        tweak[i] = static_cast<uint8_t>((sectorNum >> (8 * i)) & 0xFF);
}

} // namespace detail

class AesXtsDecrypt
{
public:
    AesXtsDecrypt() = default;
    ~AesXtsDecrypt() = default;

    AesXtsDecrypt(const AesXtsDecrypt&) = delete;
    AesXtsDecrypt& operator=(const AesXtsDecrypt&) = delete;

    // Open with 16-byte tweak and data keys (AES-128-XTS-128).
    bool Open(const uint8_t tweakKey[16], const uint8_t dataKey[16])
    {
        if (!data_.Open(dataKey))
            return false;
        if (!tweak_.Open(tweakKey))
        {
            data_.Close();
            return false;
        }
        return true;
    }

    void Close()
    {
        data_.Close();
        tweak_.Close();
    }

    bool IsOpen() const { return data_.IsOpen() && tweak_.IsOpen(); }

    // Decrypt one XTS sector in place.
    //   sector     : the sector buffer (length must be a multiple of 16)
    //   sectorNum  : the sector number used to build the tweak. For PS5 outer PFS
    //                metadata blocks pass (blockIndex | 0x800000000000); for data
    //                blocks pass the plain block index. The caller is responsible for
    //                leaving the plaintext superblock block untouched.
    bool DecryptSector(uint8_t* sector, size_t sectorLen, uint64_t sectorNum)
    {
        if (!IsOpen())
            return false;
        if (sectorLen == 0 || (sectorLen % 16) != 0)
            return false;

        uint8_t tweak[16];
        detail::MakeTweak(sectorNum, tweak);

        // Encrypt the tweak with the tweak key to get the running tweak value.
        uint8_t etweak[16];
        if (!tweak_.EncryptBlock(tweak, etweak))
            return false;

        for (size_t off = 0; off < sectorLen; off += 16)
        {
            uint8_t xored[16];
            for (int i = 0; i < 16; ++i)
                xored[i] = static_cast<uint8_t>(sector[off + i] ^ etweak[i]);

            uint8_t dec[16];
            // XTS decryption: AES-DECRYPT the tweaked ciphertext with the data key.
            if (!data_.DecryptBlock(xored, dec))
                return false;

            for (int i = 0; i < 16; ++i)
                sector[off + i] = static_cast<uint8_t>(dec[i] ^ etweak[i]);

            detail::MultiplyTweakByAlpha(etweak);
        }
        return true;
    }

    // Decrypt a whole buffer of sectors in place (len must be a multiple of sectorSize).
    bool DecryptSectors(uint8_t* buf, size_t len, size_t sectorSize, uint64_t firstSectorNum)
    {
        if (len == 0 || (len % sectorSize) != 0 || sectorSize == 0)
            return false;
        size_t sectors = len / sectorSize;
        for (size_t s = 0; s < sectors; ++s)
        {
            if (!DecryptSector(buf + s * sectorSize, sectorSize, firstSectorNum + s))
                return false;
        }
        return true;
    }

private:
    AesEcb data_;
    AesEcb tweak_;
};

// ---- 5. EKPFS (image key) derivation -----------------------------------------------------
//
// EKPFS = H( H(index_be32) || H(content_id padded to 48 with NUL) || passcode )
// where H = SHA3-256 for PS5, index = 1, content-id is 36 ASCII chars padded to 48,
// passcode is exactly 32 ASCII chars.
//
// useSha3 selects the digest primitive (SHA3-256 for PS5; SHA-256 would be the PS4
// primitive — not used here, but the reader tries both candidates per the spec).

inline bool DeriveEkpfs(const std::string& contentId, const std::string& passcode,
                        bool useSha3, uint32_t index, std::array<uint8_t, 32>& out)
{
    if (contentId.size() != 36)
        return false;
    if (passcode.size() != 32)
        return false;

    // H(index_be32)
    uint8_t indexBe[4] = {
        static_cast<uint8_t>((index >> 24) & 0xFF),
        static_cast<uint8_t>((index >> 16) & 0xFF),
        static_cast<uint8_t>((index >> 8) & 0xFF),
        static_cast<uint8_t>(index & 0xFF),
    };
    std::array<uint8_t, 32> hIndex{};
    if (useSha3)
    {
        if (!Sha3_256(indexBe, sizeof(indexBe), hIndex))
            return false;
    }
    else
    {
        // SHA-256 candidate: CNG SHA256 via BCryptHash. (PS5 uses SHA3; kept for the
        // dual-candidate probe the spec requires.)
        if (!Sha256Raw(indexBe, sizeof(indexBe), hIndex))
            return false;
    }

    // content_id padded to 48 with NUL
    std::vector<uint8_t> cidPadded(48, 0);
    std::memcpy(cidPadded.data(), contentId.data(), 36);
    std::array<uint8_t, 32> hCid{};
    if (useSha3)
    {
        if (!Sha3_256(cidPadded.data(), cidPadded.size(), hCid))
            return false;
    }
    else
    {
        if (!Sha256Raw(cidPadded.data(), cidPadded.size(), hCid))
            return false;
    }

    // data = H(index) || H(cid) || passcode
    std::vector<uint8_t> input(96);
    std::memcpy(input.data(), hIndex.data(), 32);
    std::memcpy(input.data() + 32, hCid.data(), 32);
    std::memcpy(input.data() + 64, passcode.data(), 32);

    if (useSha3)
        return Sha3_256(input.data(), input.size(), out);
    return Sha256Raw(input.data(), input.size(), out);
}

// ---- 6. XTS key ladder -------------------------------------------------------------------
//
// base   = newCrypt ? HMAC-SHA256(EKPFS, seed) : EKPFS
// encKey = HMAC-SHA256(base, index_le32 || seed)   // index = 1 (little-endian u32)
// tweakKey = encKey[0:16];  dataKey = encKey[16:32]
//
// seed is the 16-byte PFS seed at superblock offset 0x370 (plaintext block 0).

struct XtsKeys
{
    std::array<uint8_t, 32> encKey{};
    std::array<uint8_t, 16> tweakKey{};
    std::array<uint8_t, 16> dataKey{};
};

inline bool DeriveXtsKeys(const std::array<uint8_t, 32>& ekpfs,
                          const uint8_t seed[16], bool newCrypt, XtsKeys& out)
{
    std::array<uint8_t, 32> base{};
    if (newCrypt)
    {
        if (!HmacSha256(ekpfs.data(), ekpfs.size(), seed, 16, base))
            return false;
    }
    else
    {
        base = ekpfs;
    }

    // material = index_le32 || seed   (index = 1, little-endian u32)
    std::vector<uint8_t> material;
    material.reserve(4 + 16);
    material.push_back(0x01);
    material.push_back(0x00);
    material.push_back(0x00);
    material.push_back(0x00);
    material.insert(material.end(), seed, seed + 16);

    if (!HmacSha256(base.data(), base.size(), material.data(), material.size(), out.encKey))
        return false;

    std::memcpy(out.tweakKey.data(), out.encKey.data(), 16);
    std::memcpy(out.dataKey.data(), out.encKey.data() + 16, 16);
    return true;
}

// ---- 7. Default debug passcode -----------------------------------------------------------

inline constexpr const char* kDefaultDebugPasscode = "00000000000000000000000000000000";

// ---- PFS superblock constants (for the outer-PFS seed lookup) ----------------------------

namespace pfs
{
    constexpr int64_t kMagic = 20130315;
    constexpr int64_t kVersionPs5 = 2;
    constexpr size_t kSeedOffset = 0x370;
    constexpr uint64_t kNewCryptFlag = 0x2000000000000000ull;
    constexpr uint64_t kSignedSectorFlag = 0x800000000000ull;
    constexpr size_t kSectorSize = 0x1000; // 4 KiB
} // namespace pfs

} // namespace pkgcrypto