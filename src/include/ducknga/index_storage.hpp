/*
  Copyright (C) 2027  Sutou Kouhei <kou@clear-code.com>

  This library is free software; you can redistribute it and/or
  modify it under the terms of the GNU Lesser General Public
  License as published by the Free Software Foundation; either
  version 2.1 of the License, or (at your option) any later version.

  This library is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
  Lesser General Public License for more details.

  You should have received a copy of the GNU Lesser General Public
  License along with this library; if not, write to the Free Software
  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
*/

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/storage/buffer/buffer_handle.hpp"
#include "duckdb/storage/index_storage_info.hpp"

#include <groonga.hpp>

namespace duckdb {

//! Groonga files on DuckDB's buffer manager. This is a Groonga IO
//! backend.
//!
//! Each file is split into chunks. A block has multiple chunks. Blocks
//! aren't pinned while they aren't accessed. So DuckDB can evict
//! them. Dirty blocks are written to new on-disk blocks on
//! checkpoint. The list of files and their chunks is stored in the
//! options of IndexStorageInfo. Chunks for holes aren't allocated.
//!
//! DuckDB knows the on-disk blocks of an index only by
//! IndexStorageInfo::allocator_infos. So blocks are stored to it like
//! the buffers of a FixedSizeAllocator.
//!
//! A mapping is a copy of the region. Groonga writes back a mapping
//! by sync. So Groonga must flush all objects before serialization.
class DuckngaIndexStorage {
public:
	//! The key of IndexStorageInfo::options for the file list.
	static constexpr const char *FILES_OPTION_NAME = "ducknga_files";

	//! ctx is used only to open and close the IO backend.
	DuckngaIndexStorage(grn_ctx *ctx, BlockManager &block_manager);
	~DuckngaIndexStorage();

	DuckngaIndexStorage(const DuckngaIndexStorage &) = delete;
	DuckngaIndexStorage &operator=(const DuckngaIndexStorage &) = delete;

	grn_io_backend *Backend() const {
		return backend;
	}

	//! Restores files from storage information.
	void Load(const IndexStorageInfo &info);
	//! Writes all dirty blocks.
	void SerializeBlocks(QueryContext context);
	//! Returns all blocks for the WAL. They are pinned until the next
	//! serialization.
	vector<IndexBufferInfo> InitSerializationToWAL();
	//! Stores the file list and the block list to info.
	void FillInfo(IndexStorageInfo &info);
	//! Drops all blocks without freeing their on-disk blocks.
	void DisownBlocks();
	//! Frees all files.
	void Reset();
	//! Ignores writes until the next Reset() or DisownBlocks(). This
	//! is for closing a Groonga database whose changes are discarded.
	void Discard();
	bool HasFiles() const;
	idx_t GetInMemorySize() const;

private:
	struct File {
		string path;
		uint64_t size = 0;
		//! HOLE is a hole that is read as zeros.
		vector<idx_t> chunks;
		uint32_t n_opens = 0;
		bool removed = false;
	};

	// Groonga's IO backend callbacks.
	static grn_rc Open(grn_ctx *ctx, const char *path, grn_io_backend_open_flags flags, void **file, void *user_data);
	static grn_rc Close(grn_ctx *ctx, void *file, void *user_data);
	static grn_rc Read(grn_ctx *ctx, void *file, void *buffer, size_t size, uint64_t offset, void *user_data);
	static grn_rc Write(grn_ctx *ctx, void *file, const void *buffer, size_t size, uint64_t offset, void *user_data);
	static grn_rc GetSize(grn_ctx *ctx, void *file, uint64_t *size, void *user_data);
	static void *Map(grn_ctx *ctx, void *file, uint64_t offset, size_t length, void *user_data);
	static void Unmap(grn_ctx *ctx, void *file, void *start, size_t length, void *user_data);
	static grn_rc Sync(grn_ctx *ctx, void *file, void *start, size_t length, void *user_data);
	static grn_rc SyncLock(grn_ctx *ctx, void *file, const void *lock, size_t size, uint64_t offset, void *user_data);
	static bool PathExist(grn_ctx *ctx, const char *path, void *user_data);
	static grn_rc PathGetSize(grn_ctx *ctx, const char *path, uint64_t *size, void *user_data);
	static grn_rc PathTryRemove(grn_ctx *ctx, const char *path, void *user_data);
	static grn_rc PathRename(grn_ctx *ctx, const char *old_path, const char *new_path, void *user_data);
	static grn_rc PathWarm(grn_ctx *ctx, const char *path, void *user_data);

	struct Block {
		//! The on-disk block of the last checkpoint. If dirty is true,
		//! this is the old version that is freed on serialization.
		block_id_t block_id = INVALID_BLOCK;
		//! This isn't pinned. This is nullptr if the on-disk block isn't
		//! registered yet.
		shared_ptr<BlockHandle> handle;
		//! handle is a transient block that isn't written yet.
		bool dirty = false;
		//! The bit mask of used chunks.
		uint16_t used = 0;
	};

	static constexpr idx_t HOLE = DConstants::INVALID_INDEX;

	idx_t NewChunk();
	void FreeChunk(idx_t chunk);
	BufferHandle PinBlock(Block &block);
	//! Makes the block dirty.
	BufferHandle PinBlockForWrite(Block &block);
	data_ptr_t GetChunkData(BufferHandle &handle, idx_t chunk) const;
	void ClearBlocks();
	//! Runs the body of a callback. Groonga is C. So exceptions must not
	//! go through it. They are reported as a Groonga's error and
	//! error_result is returned.
	template <class RESULT, class BODY>
	RESULT RunCallback(grn_ctx *ctx, const char *tag, RESULT error_result, BODY &&body);
	void Resize(File &file, uint64_t size);
	void WriteRange(File &file, const_data_ptr_t buffer, idx_t size, uint64_t offset);
	void ReadRange(File &file, data_ptr_t buffer, idx_t size, uint64_t offset);
	//! Removes the file from the file list. Its chunks are freed when
	//! it isn't opened.
	void Unlink(map<string, unique_ptr<File>>::iterator it);
	void FreeChunks(File &file);

	grn_ctx *ctx;
	grn_io_backend *backend = nullptr;
	mutable mutex lock;
	BlockManager &block_manager;
	BufferManager &buffer_manager;
	idx_t chunk_size;
	//! The index is the block's buffer ID in FixedSizeAllocatorInfo.
	vector<Block> blocks;
	set<idx_t> blocks_with_free_space;
	//! Blocks that are referred by the last WAL serialization.
	vector<BufferHandle> wal_pins;
	map<string, unique_ptr<File>> files;
	//! Removed files that are still opened.
	vector<unique_ptr<File>> removed_files;
	atomic<idx_t> mapped_size {0};
	bool discarding = false;
};

} // namespace duckdb
