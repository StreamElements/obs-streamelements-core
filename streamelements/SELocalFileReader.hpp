#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <memory>
#include <sys/stat.h>
#include <utility>

// Holds the same open file for the size snapshot and every response chunk.
// The HTTP provider invokes ReadChunk serially, including for range requests.
class SELocalFileReader {
public:
	static constexpr std::size_t ChunkSize = 32 * 1024;
	using Buffer = char[ChunkSize];

	static std::unique_ptr<SELocalFileReader>
	Open(const std::filesystem::path &path)
	{
#ifdef _WIN32
		File file(_wfopen(path.c_str(), L"rb"), &std::fclose);
		struct _stat64 st;
		if (!file || _fstat64(_fileno(file.get()), &st) != 0 ||
		    (st.st_mode & _S_IFMT) != _S_IFREG)
			return nullptr;
#else
		File file(std::fopen(path.c_str(), "rb"), &std::fclose);
		struct stat st;
		if (!file || fstat(fileno(file.get()), &st) != 0 ||
		    !S_ISREG(st.st_mode))
			return nullptr;
#endif

		if (st.st_size < 0 ||
		    static_cast<std::uintmax_t>(st.st_size) >
			    (std::numeric_limits<std::size_t>::max)())
			return nullptr;

		return std::unique_ptr<SELocalFileReader>(new SELocalFileReader(
			std::move(file), static_cast<std::size_t>(st.st_size)));
	}

	std::size_t Size() const { return m_size; }

	// Zero means the provider must abort, not retry without advancing.
	// The range check also proves that offset fits the native file offset
	// type: m_size came from that type when we opened the file.
	std::size_t ReadChunk(std::size_t offset, std::size_t length,
			      Buffer &buffer)
	{
		if (length == 0 || offset > m_size || length > m_size - offset)
			return 0;

#ifdef _WIN32
		if (_fseeki64(m_file.get(), static_cast<std::int64_t>(offset),
			      SEEK_SET) != 0)
#else
		if (fseeko(m_file.get(), static_cast<off_t>(offset),
			   SEEK_SET) != 0)
#endif
			return 0;

		const auto count = (std::min)(length, ChunkSize);
		return std::fread(buffer, 1, count, m_file.get()) == count
			       ? count
			       : 0;
	}

private:
	using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

	SELocalFileReader(File file, std::size_t size)
		: m_file(std::move(file)), m_size(size)
	{
	}

	File m_file;
	std::size_t m_size;
};
