// Extract one file from a .lz4.zar by path, dump head bytes / full file.
#include <zarchive/zarchivereader.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

int main(int argc, char** argv)
{
	if (argc < 3)
	{
		fprintf(stderr, "usage: extract_zfile <zar> <path> [outbin] [headBytes]\n");
		return 2;
	}
	ZArchiveReader* r = ZArchiveReader::OpenFromFile(argv[1]);
	if (!r)
	{
		fprintf(stderr, "open failed\n");
		return 1;
	}
	ZArchiveNodeHandle h = r->LookUp(argv[2], true, true);
	if (h == ZARCHIVE_INVALID_NODE)
	{
		fprintf(stderr, "lookup failed: %s\n", argv[2]);
		return 1;
	}
	uint64_t sz = r->GetFileSize(h);
	fprintf(stderr, "size=%llu\n", (unsigned long long)sz);
	uint8_t head[32]{};
	uint64_t hn = sz < 32 ? sz : 32;
	r->ReadFromFile(h, 0, hn, head);
	fprintf(stderr, "head=");
	for (uint64_t i = 0; i < hn; i++) fprintf(stderr, "%02x", head[i]);
	fprintf(stderr, "\n");
	if (argc >= 4)
	{
		std::vector<uint8_t> buf(sz);
		r->ReadFromFile(h, 0, sz, buf.data());
		FILE* f = fopen(argv[3], "wb");
		fwrite(buf.data(), 1, sz, f);
		fclose(f);
		fprintf(stderr, "wrote %s\n", argv[3]);
	}
	return 0;
}