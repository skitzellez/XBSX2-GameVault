// SPDX-FileCopyrightText: 2026 Skitzelles - part of XBSX2 for Game Vault
// SPDX-License-Identifier: GPL-3.0+

#if defined(WINRT_XBOX)

#include "CDVD/GvNetFileReader.h"

#include "common/Console.h"
#include "common/Error.h"
#include "common/FileSystem.h"

#include <winsock2.h>
#include <windows.h>
#include <fcntl.h>

#include <algorithm>
#include <cstring>
#include <vector>

// libsmb2 (3rdparty/libsmb2-gv/smb2_static.lib, include/smb2/libsmb2.h): the few calls used
extern "C" {
struct smb2_stat_64
{
	uint32_t smb2_type;
	uint32_t smb2_nlink;
	uint64_t smb2_ino;
	uint64_t smb2_size;
	uint64_t times[8];
};
smb2_context* smb2_init_context(void);
void smb2_destroy_context(smb2_context* smb2);
void smb2_set_timeout(smb2_context* smb2, int seconds);
void smb2_set_security_mode(smb2_context* smb2, uint16_t security_mode);
void smb2_set_domain(smb2_context* smb2, const char* domain);
void smb2_set_password(smb2_context* smb2, const char* password);
int smb2_connect_share(smb2_context* smb2, const char* server, const char* share, const char* user);
int smb2_disconnect_share(smb2_context* smb2);
smb2fh* smb2_open(smb2_context* smb2, const char* path, int flags);
int smb2_close(smb2_context* smb2, smb2fh* fh);
int smb2_pread(smb2_context* smb2, smb2fh* fh, uint8_t* buf, uint32_t count, uint64_t offset);
int smb2_fstat(smb2_context* smb2, smb2fh* fh, smb2_stat_64* st);
uint32_t smb2_get_max_read_size(smb2_context* smb2);
const char* smb2_get_error(smb2_context* smb2);
}

namespace
{
	constexpr u16 kSigningEnabled = 0x0001; // SMB2_NEGOTIATE_SIGNING_ENABLED
	// One piece per network read: big enough that the round trips don't slow the game, small enough that a seek
	// doesn't wait for much it won't use (the threaded reader reads ahead on its own)
	constexpr u32 kChunk = 256 * 1024;

	std::mutex s_cred_lock;
	std::string s_cred_file;
	struct Cred
	{
		std::string server, share, user = "Guest", password;
	};
	std::vector<Cred> s_creds; // read from the file once, kept for reconnecting

	void Wipe(std::string& s)
	{
		std::fill(s.begin(), s.end(), '\0');
		s.clear();
	}

	void ReadCredFile()
	{
		if (s_cred_file.empty())
			return;
		const std::string file = std::move(s_cred_file);
		s_cred_file.clear();
		std::optional<std::string> text = FileSystem::ReadFileToString(file.c_str());
		if (text.has_value())
			FileSystem::WriteStringToFile(file.c_str(), std::string(text->size(), ' '));
		FileSystem::DeleteFilePath(file.c_str());
		if (!text.has_value())
			return;
		size_t at = 0;
		while (at < text->size())
		{
			size_t end = text->find('\n', at);
			if (end == std::string::npos)
				end = text->size();
			std::string line = text->substr(at, end - at);
			at = end + 1;
			while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
				line.pop_back();
			std::vector<std::string> f;
			size_t pos = 0;
			for (int i = 0; i < 3; i++)
			{
				const size_t tab = line.find('\t', pos);
				if (tab == std::string::npos)
					break;
				f.push_back(line.substr(pos, tab - pos));
				pos = tab + 1;
			}
			f.push_back(line.substr(pos));
			if (f.size() == 4)
				s_creds.push_back({f[0], f[1], f[2].empty() ? "Guest" : f[2], f[3]});
			for (auto& s : f)
				Wipe(s);
			Wipe(line);
		}
		Wipe(*text);
	}

	Cred FindCred(const std::string& server, const std::string& share)
	{
		std::lock_guard lock(s_cred_lock);
		ReadCredFile();
		for (const Cred& c : s_creds)
		{
			if (!_stricmp(c.server.c_str(), server.c_str()) && !_stricmp(c.share.c_str(), share.c_str()))
				return c;
		}
		return Cred{server, share};
	}
} // namespace

GvNetFileReader::GvNetFileReader() = default;

GvNetFileReader::~GvNetFileReader()
{
	Close2();
}

bool GvNetFileReader::IsNetPath(std::string_view path)
{
	return path.size() > 6 && _strnicmp(path.data(), "smb://", 6) == 0;
}

void GvNetFileReader::SetCredFile(std::string file)
{
	std::lock_guard lock(s_cred_lock);
	s_cred_file = std::move(file);
}

bool GvNetFileReader::Connect(Error* error)
{
	static bool wsa = [] {
		WSADATA data;
		return WSAStartup(MAKEWORD(2, 2), &data) == 0;
	}();
	(void)wsa;
	Cred c = FindCred(m_server, m_share);
	std::string user = c.user, domain;
	if (const size_t slash = user.find('\\'); slash != std::string::npos) // DOMAIN\user
	{
		domain = user.substr(0, slash);
		user = user.substr(slash + 1);
	}
	m_ctx = smb2_init_context();
	if (!m_ctx)
	{
		Error::SetStringView(error, "Game Vault network game: no memory for the connection");
		return false;
	}
	smb2_set_timeout(m_ctx, 15);
	smb2_set_security_mode(m_ctx, kSigningEnabled);
	if (!domain.empty())
		smb2_set_domain(m_ctx, domain.c_str());
	smb2_set_password(m_ctx, c.password.c_str());
	Wipe(c.password);
	if (smb2_connect_share(m_ctx, m_server.c_str(), m_share.c_str(), user.c_str()) < 0)
	{
		Error::SetStringFmt(error, "Could not reach {}\\{}: {}", m_server, m_share, smb2_get_error(m_ctx));
		Console.Error("GvNet: %s\\%s: %s", m_server.c_str(), m_share.c_str(), smb2_get_error(m_ctx));
		Drop(true);
		return false;
	}
	m_max_read = std::max<u32>(64 * 1024, std::min<u32>(smb2_get_max_read_size(m_ctx), 1u << 20));
	m_fh = smb2_open(m_ctx, m_path.c_str(), O_RDONLY);
	if (!m_fh)
	{
		Error::SetStringFmt(error, "Could not open {} on {}\\{}: {}", m_path, m_server, m_share, smb2_get_error(m_ctx));
		Console.Error("GvNet: open %s: %s", m_path.c_str(), smb2_get_error(m_ctx));
		Drop(true);
		return false;
	}
	smb2_stat_64 st = {};
	if (smb2_fstat(m_ctx, m_fh, &st) < 0 || st.smb2_size == 0)
	{
		Error::SetStringFmt(error, "Could not read the size of {}: {}", m_path, smb2_get_error(m_ctx));
		Drop(true);
		return false;
	}
	m_file_size = st.smb2_size;
	return true;
}

// libsmb2's sync calls free their wait data on a timeout but leave the request queued: closing or destroying that
// context later runs the callback on freed memory (Game Vault .1922's NAS crash). A context that failed is let go
// without that, the memory is left (a few KB, once in a long while).
void GvNetFileReader::Drop(bool failed)
{
	if (m_ctx && !failed)
	{
		if (m_fh)
			smb2_close(m_ctx, m_fh);
		smb2_disconnect_share(m_ctx);
		smb2_destroy_context(m_ctx);
	}
	m_fh = nullptr;
	m_ctx = nullptr;
}

bool GvNetFileReader::Open2(std::string filename, Error* error)
{
	m_filename = std::move(filename);
	// smb://server/share/rest -> server, share, rest with '\'
	const std::string_view rest = std::string_view(m_filename).substr(6);
	const size_t a = rest.find('/');
	const size_t b = a == std::string_view::npos ? a : rest.find('/', a + 1);
	if (a == std::string_view::npos || b == std::string_view::npos || b + 1 >= rest.size())
	{
		Error::SetStringFmt(error, "Not a network game path: {}", m_filename);
		return false;
	}
	m_server = std::string(rest.substr(0, a));
	m_share = std::string(rest.substr(a + 1, b - a - 1));
	m_path = std::string(rest.substr(b + 1));
	std::replace(m_path.begin(), m_path.end(), '/', '\\');
	std::lock_guard lock(m_lock);
	if (!Connect(error))
		return false;
	Console.WriteLn("GvNet: reading %s from %s\\%s over the network (%llu MB, reads of up to %u KB)", m_path.c_str(),
		m_server.c_str(), m_share.c_str(), static_cast<unsigned long long>(m_file_size >> 20), m_max_read >> 10);
	return true;
}

ThreadedFileReader::Chunk GvNetFileReader::ChunkForOffset(u64 offset)
{
	Chunk chunk = {};
	if (offset >= m_file_size)
	{
		chunk.chunkID = -1;
	}
	else
	{
		chunk.chunkID = offset / kChunk;
		chunk.length = static_cast<u32>(std::min<u64>(m_file_size - offset, kChunk));
		chunk.offset = static_cast<u64>(chunk.chunkID) * kChunk;
	}
	return chunk;
}

int GvNetFileReader::ReadAt(u8* dst, u32 size, u64 offset)
{
	u32 done = 0;
	while (done < size)
	{
		const u32 want = std::min(size - done, m_max_read);
		const int got = smb2_pread(m_ctx, m_fh, dst + done, want, offset + done);
		if (got < 0)
			return -1;
		if (got == 0)
			break;
		done += static_cast<u32>(got);
	}
	return static_cast<int>(done);
}

int GvNetFileReader::ReadChunk(void* dst, s64 blockID)
{
	if (blockID < 0)
		return -1;
	const u64 offset = static_cast<u64>(blockID) * kChunk;
	if (offset >= m_file_size)
		return -1;
	const u32 size = static_cast<u32>(std::min<u64>(m_file_size - offset, kChunk));
	std::lock_guard lock(m_lock);
	// a dropped connection (a PC that slept, Wi-Fi that blinked) is opened again, once per read
	for (int attempt = 0; attempt < 2; attempt++)
	{
		if (!m_ctx)
		{
			Error error;
			if (!Connect(&error))
				continue;
			Console.Warning("GvNet: connection opened again");
		}
		const int got = ReadAt(static_cast<u8*>(dst), size, offset);
		if (got >= 0)
			return got;
		Console.Error("GvNet: read of %u KB at %llu failed: %s", size >> 10, static_cast<unsigned long long>(offset),
			smb2_get_error(m_ctx));
		Drop(true);
	}
	return -1;
}

void GvNetFileReader::Close2()
{
	std::lock_guard lock(m_lock);
	Drop(false);
	m_file_size = 0;
}

u32 GvNetFileReader::GetBlockCount() const
{
	return static_cast<u32>(m_file_size / m_blocksize);
}

#endif
