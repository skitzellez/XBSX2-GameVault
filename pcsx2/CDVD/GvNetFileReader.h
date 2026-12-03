// SPDX-FileCopyrightText: 2026 Skitzelles - part of XBSX2 for Game Vault
// SPDX-License-Identifier: GPL-3.0+

#pragma once

// XBSX2 for Game Vault: a PS2 disc image played straight from a PC's shared folder or a NAS (Game Vault's network
// games), with no copy on the console first. Apps on the Xbox cannot open \\PC\share paths, so this speaks SMB2/3
// itself through libsmb2 (LGPL-2.1, the build Game Vault, Xenia and RPCS3 for Game Vault use), linked into XBSX2:
// XBSX2 updates itself by its top layer only, so a separate smb2.dll would never reach consoles that installed it
// earlier. Ported from RPCS3 for Game Vault's uwp_netgame.cpp.

#if defined(WINRT_XBOX)

#include "CDVD/ThreadedFileReader.h"

#include <mutex>
#include <string>
#include <string_view>

struct smb2_context;
struct smb2fh;

class GvNetFileReader final : public ThreadedFileReader
{
	DeclareNoncopyableObject(GvNetFileReader);

public:
	GvNetFileReader();
	~GvNetFileReader() override;

	// "smb://server/share/folder/game.iso"
	static bool IsNetPath(std::string_view path);
	// Game Vault's one-time sign-in file (lines "server<TAB>share<TAB>user<TAB>password"), from the link's netcred=:
	// read at the first open, written over and deleted; none = Guest
	static void SetCredFile(std::string file);

	bool Open2(std::string filename, Error* error) override;
	Chunk ChunkForOffset(u64 offset) override;
	int ReadChunk(void* dst, s64 blockID) override;
	void Close2() override;
	u32 GetBlockCount() const override;

private:
	bool Connect(Error* error);
	void Drop(bool failed);
	int ReadAt(u8* dst, u32 size, u64 offset);

	std::mutex m_lock; // libsmb2 contexts are not thread-safe
	smb2_context* m_ctx = nullptr;
	smb2fh* m_fh = nullptr;
	std::string m_server, m_share, m_path; // m_path: '\' separated, on the share
	u64 m_file_size = 0;
	u32 m_max_read = 64 * 1024;
};

#endif
