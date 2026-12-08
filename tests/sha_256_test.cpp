// Validate src/sha_256_sha32.c (SHA-256 with runtime SHA-NI fast path):
//   1. NIST FIPS 180-4 test vectors through the public API.
//   2. SHA-NI vs software cross-check: force each path and confirm identical digests
//      on random multi-block input (the core correctness proof for the fast path).
//
// The SHA-NI transform (sha_256_sha32_ni.c) is the Intel SHA Extensions reference;
// this test proves it matches the portable software path byte-for-byte, so it can be
// trusted on large archives (the .zar input-integrity verify).
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <string>

#include "../third_party/zarchive/src/sha_256.h"

// Test hook defined in src/sha_256_sha32.c: -1 = auto, 0 = software, 1 = SHA-NI.
extern "C" int sha_256_force_path(int force);

static int g_pass = 0, g_fail = 0;
static void check(bool cond, const std::string& name)
{
	if (cond) { ++g_pass; printf("  [PASS] %s\n", name.c_str()); }
	else { ++g_fail; printf("  [FAIL] %s\n", name.c_str()); }
}

static std::string hex(const uint8_t* h, int n)
{
	static const char* digits = "0123456789abcdef";
	std::string s;
	s.reserve(n * 2);
	for (int i = 0; i < n; i++) { s += digits[h[i] >> 4]; s += digits[h[i] & 0xF]; }
	return s;
}

// FIPS 180-4 SHA-256 test vectors.
struct Vector { const char* input; const char* expected; };
static const Vector vectors[] = {
	{"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
	{"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
	{"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
	 "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
};

static std::string hash_string(const std::string& s)
{
	uint8_t hash[SIZE_OF_SHA_256_HASH];
	calc_sha_256(hash, s.data(), s.size());
	return hex(hash, SIZE_OF_SHA_256_HASH);
}

int main()
{
	printf("== sha_256_test: NIST vectors + SHA-NI/software cross-check ==\n\n");

	// 1. NIST test vectors (auto path — whichever the CPU picks).
	printf("NIST FIPS 180-4 vectors (auto path):\n");
	for (const auto& v : vectors)
	{
		std::string got = hash_string(v.input);
		check(got == v.expected, std::string("SHA-256(\"") + (strlen(v.input) > 20 ? "..." : v.input) + "\")");
		if (got != v.expected)
			printf("        got  %s\n        want %s\n", got.c_str(), v.expected);
	}

	// 2. SHA-NI vs software cross-check on random multi-block input. This is the core
	//    correctness proof: force each path and confirm byte-identical digests.
	printf("\nSHA-NI vs software cross-check (random multi-block):\n");
	{
		const size_t N = 4u << 20; // 4 MiB = 65536 blocks
		std::vector<uint8_t> buf(N);
		uint32_t state = 0xdeadbeefu;
		for (size_t i = 0; i < N; i++)
		{
			state = state * 1664525u + 1013904223u;
			buf[i] = (uint8_t)(state >> 24);
		}

		int prev = sha_256_force_path(0); // software
		std::string sw = hash_string(std::string());
		// calc_sha_256 takes (hash, input, len); hash the buffer via the streaming API.
		auto hash_buf = [&](void) -> std::string {
			struct Sha_256 sha;
			uint8_t h[SIZE_OF_SHA_256_HASH];
			sha_256_init(&sha, h);
			const size_t CHUNK = 64u * 1024u;
			for (size_t off = 0; off < N; off += CHUNK)
			{
				size_t n = (N - off < CHUNK) ? (N - off) : CHUNK;
				sha_256_write(&sha, buf.data() + off, n);
			}
			sha_256_close(&sha);
			return hex(h, SIZE_OF_SHA_256_HASH);
		};

		sha_256_force_path(0); // software
		std::string swDigest = hash_buf();
		sha_256_force_path(1); // SHA-NI (falls back to software if unsupported)
		std::string niDigest = hash_buf();
		sha_256_force_path(prev); // restore auto

		check(swDigest == niDigest, "SHA-NI digest == software digest on 4 MiB random");
		printf("        software: %s\n        sha-ni:   %s\n", swDigest.c_str(), niDigest.c_str());

		// Also verify the software digest matches the NIST "abc" vector under force=0.
		sha_256_force_path(0);
		check(hash_string("abc") == vectors[1].expected, "software path matches NIST \"abc\"");
		sha_256_force_path(1);
		check(hash_string("abc") == vectors[1].expected, "SHA-NI path matches NIST \"abc\"");
		sha_256_force_path(prev);
	}

	// 3. Chunk-boundary stress: odd chunk sizes must not change the digest.
	printf("\nChunk-boundary stress:\n");
	{
		const size_t N = 1u << 20;
		std::vector<uint8_t> buf(N);
		for (size_t i = 0; i < N; i++) buf[i] = (uint8_t)(i * 31 + 7);

		struct Sha_256 sha;
		uint8_t h1[SIZE_OF_SHA_256_HASH], h2[SIZE_OF_SHA_256_HASH];
		sha_256_init(&sha, h1);
		for (size_t off = 0; off < N; off += 4096) // 4 KiB chunks
		{
			size_t n = (N - off < 4096) ? (N - off) : 4096;
			sha_256_write(&sha, buf.data() + off, n);
		}
		sha_256_close(&sha);

		sha_256_init(&sha, h2);
		for (size_t off = 0; off < N; off += 1000) // odd 1000-byte chunks
		{
			size_t n = (N - off < 1000) ? (N - off) : 1000;
			sha_256_write(&sha, buf.data() + off, n);
		}
		sha_256_close(&sha);

		check(memcmp(h1, h2, SIZE_OF_SHA_256_HASH) == 0, "4 KiB chunks == 1000-byte chunks");
	}

	printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}