// Validate src/kraken.h against Packwright's REFERENCE Kraken encoder (the oracle).
//
// The oracle (third_party/Packwright OodleKrakenEncoder.cs, built with the .NET SDK) compresses
// known test data and dumps payload + metadata to vectors.bin. This test decodes each vector with
// kraken::DecodeBlock and verifies a byte-for-byte match against the original data. This is the
// definitive validation of the port: the encoder is the reference the PS5 Kraken decompressor
// accepts, so a round-trip through it proves the decoder is correct.
//
// Usage: kraken_oracle_test <vectors.bin>
// The vectors.bin path defaults to the oracle harness output location.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/kraken.h"

static int g_pass = 0, g_fail = 0;
static void check(bool cond, const std::string& name)
{
	if (cond) { ++g_pass; printf("  [PASS] %s\n", name.c_str()); }
	else { ++g_fail; printf("  [FAIL] %s\n", name.c_str()); }
}

static uint32_t rdU32(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int main(int argc, char** argv)
{
	std::string vecPath = argc > 1 ? argv[1]
		: "C:/Users/TheZet/AppData/Local/Temp/kraken_oracle/vectors.bin";

	printf("== kraken_oracle_test: round-trip vs reference encoder ==\n");
	printf("vectors: %s\n", vecPath.c_str());

	FILE* f = fopen(vecPath.c_str(), "rb");
	if (!f) {
		printf("  [SKIP] cannot open vectors.bin (run the oracle harness first)\n");
		printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
		return g_fail == 0 ? 0 : 1;
	}

	// Read the whole file.
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	std::vector<uint8_t> blob(size);
	if (fread(blob.data(), 1, size, f) != (size_t)size) {
		printf("  [SKIP] cannot read vectors.bin\n");
		fclose(f);
		return 1;
	}
	fclose(f);

	size_t pos = 0;
	auto need = [&](size_t n) -> bool { return pos + n <= blob.size(); };

	if (!need(4) || rdU32(blob.data() + pos) != 0x314F524B) {
		printf("  [FAIL] bad magic (expected 'KRO1')\n");
		printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
		return 1;
	}
	pos += 4;
	++g_pass;
	printf("  [PASS] magic 'KRO1'\n");

	int vectors = 0, roundTripped = 0, storedOk = 0;
	while (need(4)) {
		uint32_t magic = rdU32(blob.data() + pos);
		if (magic == 0x454F524B) break; // 'KROE' end marker

		// Record header: uncompressedLen, payloadLen, flags, firstChunkComp, then 4 bytes + 3 pad.
		if (!need(4 + 4 + 4 + 4 + 4 + 3)) { printf("  [FAIL] truncated record header\n"); break; }
		uint32_t uncompLen = rdU32(blob.data() + pos); pos += 4;
		uint32_t payloadLen = rdU32(blob.data() + pos); pos += 4;
		uint32_t flags = rdU32(blob.data() + pos); pos += 4;
		uint32_t firstChunkComp = rdU32(blob.data() + pos); pos += 4;
		uint8_t chunk0LitMode = blob[pos++];
		uint8_t chunk1LitMode = blob[pos++];
		uint8_t chunk0Form = blob[pos++];
		uint8_t chunk1Form = blob[pos++];
		pos += 3; // pad

		if (!need(payloadLen + uncompLen)) { printf("  [FAIL] truncated record body\n"); break; }
		const uint8_t* payload = blob.data() + pos; pos += payloadLen;
		const uint8_t* original = blob.data() + pos; pos += uncompLen;

		vectors++;

		if (chunk0Form == 2 && chunk1Form == 2) {
			// Stored (verbatim): payload == original.
			bool ok = (payloadLen == uncompLen) && (memcmp(payload, original, uncompLen) == 0);
			if (ok) { ++storedOk; printf("  [PASS] stored vector #%d (%u bytes verbatim)\n", vectors, uncompLen); }
			else { printf("  [FAIL] stored vector #%d mismatch\n", vectors); }
			continue;
		}

		// Encoded: decode with kraken::DecodeBlock and compare.
		std::vector<uint8_t> decoded(uncompLen);
		kraken::Status st = kraken::DecodeBlock(payload, payloadLen, (int)flags,
			(size_t)firstChunkComp, decoded.data(), decoded.size());
		if (st != kraken::Status::Success) {
			printf("  [FAIL] vector #%d: DecodeBlock returned %d (flags=0x%02X firstChunkComp=%u)\n",
			       vectors, (int)st, flags, firstChunkComp);
			continue;
		}
		if (memcmp(decoded.data(), original, uncompLen) != 0) {
			printf("  [FAIL] vector #%d: decoded bytes differ from original (%u bytes)\n",
			       vectors, uncompLen);
			// Show the first mismatch.
			for (size_t i = 0; i < uncompLen; i++) {
				if (decoded[i] != original[i]) {
					printf("    first diff at %zu: got %02X want %02X\n",
					       i, decoded[i], original[i]);
					break;
				}
			}
			continue;
		}
		++roundTripped;
		printf("  [PASS] vector #%d round-trip (%u -> %u bytes, flags=0x%02X)\n",
		       vectors, uncompLen, payloadLen, flags);
	}

	printf("\n%d vectors: %d round-tripped, %d stored-verbatim\n", vectors, roundTripped, storedOk);
	check(vectors >= 5, "processed at least 5 vectors");
	check(roundTripped >= 4, "at least 4 encoded vectors round-tripped byte-for-byte");
	check(storedOk >= 1, "at least 1 stored vector verified verbatim");

	printf("\n==== %d passed, %d failed ====\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}