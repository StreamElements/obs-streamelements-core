#include "streamelements/SELocalFileReader.hpp"

#include <chrono>
#include <cstring>
#include <fstream>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#endif

namespace fs = std::filesystem;

namespace {
int failures = 0;

void check(bool condition, const char *description)
{
	if (!condition) {
		std::fprintf(stderr, "FAIL: %s\n", description);
		++failures;
	}
}

bool prepareSparse(const fs::path &path)
{
#ifdef _WIN32
	const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
				      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
				      nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;

	DWORD count = 0;
	const bool ok = DeviceIoControl(file, FSCTL_SET_SPARSE, nullptr, 0,
					nullptr, 0, &count, nullptr) != 0;
	CloseHandle(file);
	return ok;
#else
	(void)path; // Extending a regular file with truncate creates a hole.
	return true;
#endif
}
} // namespace

int main()
{
	const auto ticks =
		std::chrono::steady_clock::now().time_since_epoch().count();
	const auto dir = fs::temp_directory_path() /
			 ("se-local-file-reader-" + std::to_string(ticks));
	if (!fs::create_directory(dir))
		return 1;
	struct Cleanup {
		fs::path path;
		~Cleanup()
		{
			std::error_code ec;
			fs::remove_all(path, ec);
		}
	} cleanup{dir};

	const auto path = dir / fs::u8path("asset-\xe2\x98\x83.bin");
	check(!SELocalFileReader::Open(path), "missing file is rejected");
	check(!SELocalFileReader::Open(dir), "directory is rejected");
	{
		std::ofstream create(path, std::ios::binary);
	}
	{
		const auto empty = SELocalFileReader::Open(path);
		check(empty && empty->Size() == 0, "empty file opens");
	}

	std::string data(2 * SELocalFileReader::ChunkSize + 19, '\0');
	for (std::size_t i = 0; i < data.size(); ++i)
		data[i] = static_cast<char>(i % 251);
	{
		std::ofstream out(path, std::ios::binary | std::ios::trunc);
		out.write(data.data(), data.size());
		if (!out)
			return 1;
	}

	auto file = SELocalFileReader::Open(path);
	if (!file) {
		check(false, "open a regular file with a Unicode name");
		return 1;
	}
	const auto size = file->Size();
	check(size == data.size(), "length comes from the open file");
	SELocalFileReader::Buffer buffer;
	check(file->ReadChunk(0, size, buffer) == sizeof buffer &&
		      std::memcmp(buffer, data.data(), sizeof buffer) == 0,
	      "long request yields one bounded chunk");
	check(file->ReadChunk(size - 19, 19, buffer) == 19 &&
		      std::memcmp(buffer, data.data() + size - 19, 19) == 0,
	      "range read uses the requested offset");
	check(file->ReadChunk(3, 5, buffer) == 5 &&
		      std::memcmp(buffer, data.data() + 3, 5) == 0,
	      "nonsequential range can seek backwards");
	check(file->ReadChunk(size, 1, buffer) == 0,
	      "offset at EOF yields failure instead of retrying");
	check(file->ReadChunk(size + 1, 1, buffer) == 0,
	      "offset past EOF is rejected");
	check(file->ReadChunk(0, 0, buffer) == 0,
	      "empty chunk makes no progress");
	check(file->ReadChunk(10, (std::numeric_limits<std::size_t>::max)(),
			      buffer) == 0,
	      "out-of-range length is rejected without integer wrap");

	// Another writer can truncate a file after its size was advertised.
	// The provider must fail rather than retrying or sending stale bytes.
	std::error_code ec;
	fs::resize_file(path, 8, ec);
	check(!ec && file->ReadChunk(size - 19, 19, buffer) == 0,
	      "short read after truncation aborts the response");
	file.reset();

	if (prepareSparse(path)) {
		const auto bigSize =
			static_cast<std::size_t>(INT64_C(0x80000000) + 99);
		fs::resize_file(path, bigSize, ec);
		file = ec ? nullptr : SELocalFileReader::Open(path);
		check(file && file->Size() == bigSize,
		      "size snapshot supports a file larger than INT_MAX");
		if (file) {
			check(file->ReadChunk(0, bigSize, buffer) ==
				      sizeof buffer,
			      "large valid length is bounded before any narrowing");
			check(file->ReadChunk(bigSize - 1, 1, buffer) == 1 &&
				      buffer[0] == '\0',
			      "native seek reads offsets beyond INT_MAX");
		}
	} else {
		std::puts("Skipping large-file case: no sparse-file support");
	}

	return failures != 0;
}
