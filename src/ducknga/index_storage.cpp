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

#include "ducknga/index_storage.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/storage/block_manager.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include <groonga/plugin.h>

#include <bitset>
#include <cinttypes>
#include <cstdlib>
#include <cstring>

namespace duckdb {

namespace {

constexpr uint32_t FILES_FORMAT_VERSION = 1;

constexpr MemoryTag MEMORY_TAG = MemoryTag::EXTENSION;

// Groonga's flags are signed int macros.
constexpr grn_io_backend_open_flags OPEN_FLAG_CREATE = GRN_IO_BACKEND_OPEN_FLAG_CREATE;
constexpr grn_io_backend_open_flags OPEN_FLAG_EXCLUSIVE = GRN_IO_BACKEND_OPEN_FLAG_EXCLUSIVE;

constexpr idx_t CHUNKS_PER_BLOCK = 16;
constexpr uint16_t ALL_CHUNKS = 0xFFFF;

idx_t ComputeChunkSize(BlockManager &block_manager) {
	return AlignValueFloor(block_manager.GetBlockSize() / CHUNKS_PER_BLOCK);
}

bool IsZero(const_data_ptr_t data, idx_t size) {
	for (idx_t i = 0; i < size; i++) {
		if (data[i] != 0) {
			return false;
		}
	}
	return true;
}

// This is placed before the returned address of a mapping because
// sync and unmap don't receive the offset. This is 16 bytes to keep
// the returned address aligned.
union MapHeader {
	uint64_t offset;
	uint8_t padding[16];
};

MapHeader *GetMapHeader(void *start) {
	return static_cast<MapHeader *>(start) - 1;
}

class FilesWriter {
public:
	template <class T>
	void Write(T value) {
		data.append(reinterpret_cast<const char *>(&value), sizeof(T));
	}

	void WriteString(const string &value) {
		Write<uint64_t>(value.size());
		data.append(value);
	}

	string data;
};

class FilesReader {
public:
	explicit FilesReader(const string &data) : data(data) {
	}

	template <class T>
	T Read() {
		T value;
		Check(sizeof(T));
		memcpy(&value, data.data() + offset, sizeof(T));
		offset += sizeof(T);
		return value;
	}

	string ReadString() {
		auto size = Read<uint64_t>();
		Check(size);
		string value = data.substr(offset, size);
		offset += size;
		return value;
	}

	bool IsEnd() const {
		return offset == data.size();
	}

private:
	void Check(uint64_t size) const {
		if (size > data.size() - offset) {
			throw SerializationException("ducknga: broken DUCKNGA index storage information: too short");
		}
	}

	const string &data;
	idx_t offset = 0;
};

} // namespace

// Callbacks are called by Groonga, which is written in C. So they
// must not throw. They report errors to ctx instead.
template <class RESULT, class BODY>
RESULT DuckngaIndexStorage::RunCallback(grn_ctx *ctx, const char *tag, RESULT error_result, BODY &&body) {
	try {
		return body();
	} catch (std::exception &exception) {
		GRN_PLUGIN_ERROR(ctx, GRN_INPUT_OUTPUT_ERROR, "[ducknga][storage][%s] %s", tag, exception.what());
	}
	return error_result;
}

DuckngaIndexStorage::DuckngaIndexStorage(grn_ctx *ctx_p, BlockManager &block_manager_p)
    : ctx(ctx_p), block_manager(block_manager_p), buffer_manager(block_manager_p.buffer_manager),
      chunk_size(ComputeChunkSize(block_manager_p)) {
	backend = grn_io_backend_open(ctx, this);
	if (!backend) {
		throw IOException("ducknga: failed to open Groonga IO backend: %s", ctx->errbuf);
	}
	grn_io_backend_set_open_func(ctx, backend, Open);
	grn_io_backend_set_close_func(ctx, backend, Close);
	grn_io_backend_set_read_func(ctx, backend, Read);
	grn_io_backend_set_write_func(ctx, backend, Write);
	grn_io_backend_set_get_size_func(ctx, backend, GetSize);
	grn_io_backend_set_map_func(ctx, backend, Map);
	grn_io_backend_set_unmap_func(ctx, backend, Unmap);
	grn_io_backend_set_sync_func(ctx, backend, Sync);
	grn_io_backend_set_sync_lock_func(ctx, backend, SyncLock);
	grn_io_backend_set_path_exist_func(ctx, backend, PathExist);
	grn_io_backend_set_path_get_size_func(ctx, backend, PathGetSize);
	grn_io_backend_set_path_try_remove_func(ctx, backend, PathTryRemove);
	grn_io_backend_set_path_rename_func(ctx, backend, PathRename);
	grn_io_backend_set_path_warm_func(ctx, backend, PathWarm);
	grn_io_backend_set_write_back_on_sync(ctx, backend, true);
}

DuckngaIndexStorage::~DuckngaIndexStorage() {
	grn_io_backend_close(ctx, backend);
}

void DuckngaIndexStorage::Load(const IndexStorageInfo &info) {
	lock_guard<mutex> guard(lock);
	if (info.allocator_infos.size() != 1) {
		throw SerializationException("ducknga: DUCKNGA index must have one allocator: %llu",
		                             info.allocator_infos.size());
	}
	auto &allocator_info = info.allocator_infos[0];
	if (allocator_info.segment_size != chunk_size) {
		throw SerializationException("ducknga: DUCKNGA index chunk size is different: %llu: expected: %llu",
		                             allocator_info.segment_size, chunk_size);
	}
	auto it = info.options.find(FILES_OPTION_NAME);
	if (it == info.options.end() || it->second.IsNull() || it->second.type().id() != LogicalTypeId::BLOB) {
		throw SerializationException("ducknga: DUCKNGA index storage information doesn't have file list");
	}
	auto n_blocks = allocator_info.buffer_ids.size();
	if (allocator_info.block_pointers.size() != n_blocks || allocator_info.segment_counts.size() != n_blocks ||
	    (allocator_info.transient_block_handles && allocator_info.transient_block_handles->size() != n_blocks)) {
		throw SerializationException("ducknga: broken DUCKNGA index storage information: "
		                             "the numbers of blocks are different");
	}
	for (idx_t i = 0; i < n_blocks; i++) {
		auto nth_block = allocator_info.buffer_ids[i];
		if (nth_block >= blocks.size()) {
			blocks.resize(nth_block + 1);
		}
		auto &block = blocks[nth_block];
		if (allocator_info.transient_block_handles) {
			// The storage information keeps using this block. This
			// block is copied on write because dirty is false.
			block.handle = (*allocator_info.transient_block_handles)[i];
		} else {
			block.block_id = allocator_info.block_pointers[i].block_id;
		}
	}

	auto &data = StringValue::Get(it->second);
	FilesReader reader(data);
	auto version = reader.Read<uint32_t>();
	if (version != FILES_FORMAT_VERSION) {
		throw SerializationException("ducknga: unsupported DUCKNGA index storage format: %u", version);
	}
	auto n_files = reader.Read<uint64_t>();
	for (uint64_t i = 0; i < n_files; i++) {
		auto file = make_uniq<File>();
		file->path = reader.ReadString();
		file->size = reader.Read<uint64_t>();
		auto n_chunks = reader.Read<uint64_t>();
		if (n_chunks != (file->size + chunk_size - 1) / chunk_size) {
			throw SerializationException("ducknga: broken DUCKNGA index storage information: <%s>: "
			                             "the number of chunks is %llu but the size is %llu",
			                             file->path, n_chunks, file->size);
		}
		file->chunks.resize(n_chunks);
		for (auto &chunk : file->chunks) {
			chunk = reader.Read<idx_t>();
			if (chunk == HOLE) {
				continue;
			}
			auto nth_block = chunk / CHUNKS_PER_BLOCK;
			auto mask = static_cast<uint16_t>(1U << (chunk % CHUNKS_PER_BLOCK));
			auto valid = nth_block < blocks.size() && !(blocks[nth_block].used & mask) &&
			             (blocks[nth_block].handle || blocks[nth_block].block_id != INVALID_BLOCK);
			if (!valid) {
				throw SerializationException("ducknga: broken DUCKNGA index storage information: <%s>: "
				                             "invalid chunk: %llu",
				                             file->path, chunk);
			}
			blocks[nth_block].used |= mask;
		}
		auto path = file->path;
		files[path] = std::move(file);
	}
	if (!reader.IsEnd()) {
		throw SerializationException("ducknga: broken DUCKNGA index storage information: garbage at the end");
	}
	for (idx_t i = 0; i < blocks.size(); i++) {
		if (blocks[i].used != ALL_CHUNKS) {
			blocks_with_free_space.insert(i);
		}
	}
}

void DuckngaIndexStorage::SerializeBlocks() {
	lock_guard<mutex> guard(lock);
	auto &context = buffer_manager.GetDatabase().GetContext();
	for (auto &block : blocks) {
		if (!block.dirty) {
			continue;
		}
		// On-disk blocks aren't overwritten. The old block is freed
		// after the checkpoint.
		if (block.block_id != INVALID_BLOCK) {
			block_manager.MarkBlockAsModified(block.block_id);
		}
		block.block_id = block_manager.GetFreeBlockIdForCheckpoint();
		block.handle = block_manager.ConvertToPersistent(context, block.block_id, std::move(block.handle));
		block.dirty = false;
	}
}

vector<IndexBufferInfo> DuckngaIndexStorage::InitSerializationToWAL() {
	lock_guard<mutex> guard(lock);
	vector<IndexBufferInfo> buffers;
	for (auto &block : blocks) {
		if (block.used == 0) {
			continue;
		}
		// This registers the block if it isn't registered yet.
		PinBlock(block);
		auto n_chunks = std::bitset<CHUNKS_PER_BLOCK>(block.used).count();
		// The buffer keeps the block pinned while DuckDB writes it.
		auto buffer =
		    make_shared_ptr<FixedSizeBuffer>(block_manager, n_chunks, block_manager.GetBlockSize(), block.handle);
		buffers.emplace_back(std::move(buffer), block_manager.GetBlockSize());
	}
	return buffers;
}

void DuckngaIndexStorage::FillInfo(IndexStorageInfo &info) {
	lock_guard<mutex> guard(lock);
	FilesWriter writer;
	writer.Write<uint32_t>(FILES_FORMAT_VERSION);
	writer.Write<uint64_t>(files.size());
	for (auto &entry : files) {
		auto &file = *entry.second;
		writer.WriteString(file.path);
		writer.Write<uint64_t>(file.size);
		writer.Write<uint64_t>(file.chunks.size());
		for (auto &chunk : file.chunks) {
			writer.Write<idx_t>(chunk);
		}
	}
	info.options[FILES_OPTION_NAME] = Value::BLOB(const_data_ptr_cast(writer.data.data()), writer.data.size());
	// This must be the same order as InitSerializationToWAL().
	FixedSizeAllocatorInfo allocator_info;
	allocator_info.segment_size = chunk_size;
	for (idx_t i = 0; i < blocks.size(); i++) {
		auto &block = blocks[i];
		if (block.used == 0) {
			continue;
		}
		allocator_info.buffer_ids.push_back(i);
		allocator_info.block_pointers.emplace_back(block.block_id, 0U);
		allocator_info.segment_counts.push_back(std::bitset<CHUNKS_PER_BLOCK>(block.used).count());
		allocator_info.allocation_sizes.push_back(block_manager.GetBlockSize());
		if (block.used != ALL_CHUNKS) {
			allocator_info.buffers_with_free_space.push_back(i);
		}
	}
	info.allocator_infos.push_back(std::move(allocator_info));
}

void DuckngaIndexStorage::DisownBlocks() {
	lock_guard<mutex> guard(lock);
	ClearBlocks();
}

void DuckngaIndexStorage::Reset() {
	lock_guard<mutex> guard(lock);
	for (auto &block : blocks) {
		// This is also called on shutdown. So this must not throw like
		// the destructor of FixedSizeBuffer.
		try {
			if (block.block_id != INVALID_BLOCK) {
				block_manager.MarkBlockAsModified(block.block_id);
			}
		} catch (...) { // NOLINT
		}
	}
	ClearBlocks();
}

void DuckngaIndexStorage::ClearBlocks() {
	blocks.clear();
	blocks_with_free_space.clear();
	files.clear();
	removed_files.clear();
	discarding = false;
}

void DuckngaIndexStorage::Discard() {
	lock_guard<mutex> guard(lock);
	discarding = true;
}

bool DuckngaIndexStorage::HasFiles() const {
	lock_guard<mutex> guard(lock);
	return !files.empty();
}

idx_t DuckngaIndexStorage::GetInMemorySize() const {
	lock_guard<mutex> guard(lock);
	idx_t n_dirty_blocks = 0;
	for (auto &block : blocks) {
		if (block.dirty) {
			n_dirty_blocks++;
		}
	}
	return n_dirty_blocks * block_manager.GetBlockAllocSize() + mapped_size;
}

grn_rc DuckngaIndexStorage::Open(grn_ctx *ctx, const char *path, grn_io_backend_open_flags flags, void **file,
                                 void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	return storage->RunCallback(ctx, "open", GRN_INPUT_OUTPUT_ERROR, [&]() {
		lock_guard<mutex> guard(storage->lock);
		auto it = storage->files.find(path);
		File *target = nullptr;
		if (it == storage->files.end()) {
			if (!(flags & OPEN_FLAG_CREATE)) {
				GRN_PLUGIN_ERROR(ctx, GRN_NO_SUCH_FILE_OR_DIRECTORY, "[ducknga][storage][open] doesn't exist: <%s>",
				                 path);
				return ctx->rc;
			}
			auto new_file = make_uniq<File>();
			new_file->path = path;
			target = new_file.get();
			storage->files[path] = std::move(new_file);
		} else {
			if ((flags & OPEN_FLAG_CREATE) && (flags & OPEN_FLAG_EXCLUSIVE)) {
				GRN_PLUGIN_ERROR(ctx, GRN_FILE_EXISTS, "[ducknga][storage][open] already exists: <%s>", path);
				return ctx->rc;
			}
			target = it->second.get();
		}
		target->n_opens++;
		*file = target;
		return GRN_SUCCESS;
	});
}

grn_rc DuckngaIndexStorage::Close(grn_ctx *ctx, void *file, void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	return storage->RunCallback(ctx, "close", GRN_INPUT_OUTPUT_ERROR, [&]() {
		auto target = static_cast<File *>(file);
		lock_guard<mutex> guard(storage->lock);
		target->n_opens--;
		if (target->removed && target->n_opens == 0) {
			storage->FreeChunks(*target);
			auto &removed_files = storage->removed_files;
			for (auto it = removed_files.begin(); it != removed_files.end(); ++it) {
				if (it->get() == target) {
					removed_files.erase(it);
					break;
				}
			}
		}
		return GRN_SUCCESS;
	});
}

grn_rc DuckngaIndexStorage::Read(grn_ctx *ctx, void *file, void *buffer, size_t size, uint64_t offset,
                                 void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	return storage->RunCallback(ctx, "read", GRN_INPUT_OUTPUT_ERROR, [&]() {
		auto target = static_cast<File *>(file);
		lock_guard<mutex> guard(storage->lock);
		if (offset + size > target->size) {
			GRN_PLUGIN_ERROR(ctx, GRN_INPUT_OUTPUT_ERROR,
			                 "[ducknga][storage][read] out of range: <%s>: <%" PRIu64 "+%zu"
			                 ">/<%" PRIu64 ">",
			                 target->path.c_str(), offset, size, target->size);
			return ctx->rc;
		}
		storage->ReadRange(*target, static_cast<data_ptr_t>(buffer), size, offset);
		return GRN_SUCCESS;
	});
}

grn_rc DuckngaIndexStorage::Write(grn_ctx *ctx, void *file, const void *buffer, size_t size, uint64_t offset,
                                  void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	return storage->RunCallback(ctx, "write", GRN_INPUT_OUTPUT_ERROR, [&]() {
		auto target = static_cast<File *>(file);
		lock_guard<mutex> guard(storage->lock);
		storage->WriteRange(*target, static_cast<const_data_ptr_t>(buffer), size, offset);
		return GRN_SUCCESS;
	});
}

grn_rc DuckngaIndexStorage::GetSize(grn_ctx *ctx, void *file, uint64_t *size, void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	auto target = static_cast<File *>(file);
	lock_guard<mutex> guard(storage->lock);
	*size = target->size;
	return GRN_SUCCESS;
}

void *DuckngaIndexStorage::Map(grn_ctx *ctx, void *file, uint64_t offset, size_t length, void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	return storage->RunCallback<void *>(ctx, "map", nullptr, [&]() -> void * {
		auto target = static_cast<File *>(file);
		auto header = static_cast<MapHeader *>(malloc(sizeof(MapHeader) + length));
		if (!header) {
			GRN_PLUGIN_ERROR(ctx, GRN_NO_MEMORY_AVAILABLE,
			                 "[ducknga][storage][map] failed to allocate: <%s>: <%" PRIu64 "+%zu>",
			                 target->path.c_str(), offset, length);
			return nullptr;
		}
		header->offset = offset;
		auto address = header + 1;
		try {
			lock_guard<mutex> guard(storage->lock);
			storage->Resize(*target, offset + length);
			storage->ReadRange(*target, reinterpret_cast<data_ptr_t>(address), length, offset);
		} catch (...) {
			free(header);
			throw;
		}
		storage->mapped_size += length;
		return address;
	});
}

void DuckngaIndexStorage::Unmap(grn_ctx *ctx, void *file, void *start, size_t length, void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	storage->mapped_size -= length;
	free(GetMapHeader(start));
}

grn_rc DuckngaIndexStorage::Sync(grn_ctx *ctx, void *file, void *start, size_t length, void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	return storage->RunCallback(ctx, "sync", GRN_INPUT_OUTPUT_ERROR, [&]() {
		auto target = static_cast<File *>(file);
		lock_guard<mutex> guard(storage->lock);
		storage->WriteRange(*target, static_cast<const_data_ptr_t>(start), length, GetMapHeader(start)->offset);
		return GRN_SUCCESS;
	});
}

// The index is serialized only after Groonga flushes all objects
// while no other operation holds a lock. So a lock doesn't need to be
// written here.
grn_rc DuckngaIndexStorage::SyncLock(grn_ctx *ctx, void *file, const void *lock, size_t size, uint64_t offset,
                                     void *user_data) {
	return GRN_SUCCESS;
}

bool DuckngaIndexStorage::PathExist(grn_ctx *ctx, const char *path, void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	lock_guard<mutex> guard(storage->lock);
	return storage->files.find(path) != storage->files.end();
}

grn_rc DuckngaIndexStorage::PathGetSize(grn_ctx *ctx, const char *path, uint64_t *size, void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	lock_guard<mutex> guard(storage->lock);
	auto it = storage->files.find(path);
	if (it == storage->files.end()) {
		GRN_PLUGIN_ERROR(ctx, GRN_NO_SUCH_FILE_OR_DIRECTORY, "[ducknga][storage][path][get-size] doesn't exist: <%s>",
		                 path);
		return ctx->rc;
	}
	*size = it->second->size;
	return GRN_SUCCESS;
}

// This must not report an error to ctx.
grn_rc DuckngaIndexStorage::PathTryRemove(grn_ctx *ctx, const char *path, void *user_data) {
	try {
		auto storage = static_cast<DuckngaIndexStorage *>(user_data);
		lock_guard<mutex> guard(storage->lock);
		auto it = storage->files.find(path);
		if (it == storage->files.end()) {
			return GRN_NO_SUCH_FILE_OR_DIRECTORY;
		}
		storage->Unlink(it);
		return GRN_SUCCESS;
	} catch (std::exception &) {
		return GRN_INPUT_OUTPUT_ERROR;
	}
}

grn_rc DuckngaIndexStorage::PathRename(grn_ctx *ctx, const char *old_path, const char *new_path, void *user_data) {
	auto storage = static_cast<DuckngaIndexStorage *>(user_data);
	return storage->RunCallback(ctx, "path][rename", GRN_INPUT_OUTPUT_ERROR, [&]() {
		lock_guard<mutex> guard(storage->lock);
		auto &files = storage->files;
		auto it = files.find(old_path);
		if (it == files.end()) {
			GRN_PLUGIN_ERROR(ctx, GRN_NO_SUCH_FILE_OR_DIRECTORY,
			                 "[ducknga][storage][path][rename] doesn't exist: <%s> -> <%s>", old_path, new_path);
			return ctx->rc;
		}
		if (strcmp(old_path, new_path) == 0) {
			return GRN_SUCCESS;
		}
		auto existing = files.find(new_path);
		if (existing != files.end()) {
			storage->Unlink(existing);
		}
		auto file = std::move(it->second);
		files.erase(it);
		file->path = new_path;
		files[new_path] = std::move(file);
		return GRN_SUCCESS;
	});
}

// Blocks are loaded on demand. So this does nothing.
grn_rc DuckngaIndexStorage::PathWarm(grn_ctx *ctx, const char *path, void *user_data) {
	return GRN_SUCCESS;
}

void DuckngaIndexStorage::Resize(File &file, uint64_t size) {
	if (size <= file.size) {
		return;
	}
	file.size = size;
	file.chunks.resize((size + chunk_size - 1) / chunk_size, HOLE);
}

void DuckngaIndexStorage::WriteRange(File &file, const_data_ptr_t buffer, idx_t size, uint64_t offset) {
	if (discarding) {
		return;
	}
	Resize(file, offset + size);
	while (size > 0) {
		auto nth_chunk = offset / chunk_size;
		auto chunk_offset = offset % chunk_size;
		auto length = MinValue<idx_t>(chunk_size - chunk_offset, size);
		auto &chunk = file.chunks[nth_chunk];
		if (chunk == HOLE) {
			// Groonga writes back whole mappings. Most of a new
			// mapping may not be used yet.
			if (!IsZero(buffer, length)) {
				auto new_chunk = NewChunk();
				BufferHandle handle;
				try {
					handle = PinBlockForWrite(blocks[new_chunk / CHUNKS_PER_BLOCK]);
				} catch (...) {
					// The file must not refer to a chunk that has no data.
					FreeChunk(new_chunk);
					throw;
				}
				chunk = new_chunk;
				auto data = GetChunkData(handle, chunk);
				memset(data, 0, chunk_size);
				memcpy(data + chunk_offset, buffer, length);
			}
		} else {
			auto &block = blocks[chunk / CHUNKS_PER_BLOCK];
			auto handle = PinBlock(block);
			// Groonga writes back whole mappings even when only a
			// part of them is changed. Unchanged blocks must not be
			// written on checkpoint.
			if (memcmp(GetChunkData(handle, chunk) + chunk_offset, buffer, length) != 0) {
				handle = PinBlockForWrite(block);
				memcpy(GetChunkData(handle, chunk) + chunk_offset, buffer, length);
			}
		}
		buffer += length;
		offset += length;
		size -= length;
	}
}

void DuckngaIndexStorage::ReadRange(File &file, data_ptr_t buffer, idx_t size, uint64_t offset) {
	while (size > 0) {
		auto nth_chunk = offset / chunk_size;
		auto chunk_offset = offset % chunk_size;
		auto length = MinValue<idx_t>(chunk_size - chunk_offset, size);
		auto chunk = nth_chunk < file.chunks.size() ? file.chunks[nth_chunk] : HOLE;
		if (chunk != HOLE) {
			auto handle = PinBlock(blocks[chunk / CHUNKS_PER_BLOCK]);
			memcpy(buffer, GetChunkData(handle, chunk) + chunk_offset, length);
		} else {
			memset(buffer, 0, length);
		}
		buffer += length;
		offset += length;
		size -= length;
	}
}

void DuckngaIndexStorage::Unlink(map<string, unique_ptr<File>>::iterator it) {
	auto file = std::move(it->second);
	files.erase(it);
	if (file->n_opens == 0) {
		FreeChunks(*file);
	} else {
		file->removed = true;
		removed_files.push_back(std::move(file));
	}
}

void DuckngaIndexStorage::FreeChunks(File &file) {
	for (auto &chunk : file.chunks) {
		if (chunk != HOLE) {
			FreeChunk(chunk);
			chunk = HOLE;
		}
	}
}

idx_t DuckngaIndexStorage::NewChunk() {
	if (blocks_with_free_space.empty()) {
		blocks_with_free_space.insert(blocks.size());
		blocks.emplace_back();
	}
	auto nth_block = *blocks_with_free_space.begin();
	auto &block = blocks[nth_block];
	idx_t nth_chunk = 0;
	while (block.used & (1U << nth_chunk)) {
		nth_chunk++;
	}
	block.used |= static_cast<uint16_t>(1U << nth_chunk);
	if (block.used == ALL_CHUNKS) {
		blocks_with_free_space.erase(nth_block);
	}
	return nth_block * CHUNKS_PER_BLOCK + nth_chunk;
}

void DuckngaIndexStorage::FreeChunk(idx_t chunk) {
	auto nth_block = chunk / CHUNKS_PER_BLOCK;
	auto &block = blocks[nth_block];
	block.used &= static_cast<uint16_t>(~(1U << (chunk % CHUNKS_PER_BLOCK)));
	blocks_with_free_space.insert(nth_block);
	if (block.used != 0) {
		return;
	}
	// The block is reused by NewChunk().
	if (block.block_id != INVALID_BLOCK) {
		block_manager.MarkBlockAsModified(block.block_id);
	}
	block = Block();
}

BufferHandle DuckngaIndexStorage::PinBlock(Block &block) {
	if (!block.handle) {
		block.handle = block_manager.RegisterBlock(block.block_id);
	}
	return buffer_manager.Pin(block.handle);
}

BufferHandle DuckngaIndexStorage::PinBlockForWrite(Block &block) {
	if (block.dirty) {
		return buffer_manager.Pin(block.handle);
	}
	// On-disk blocks aren't changed. So changes are written to a new
	// transient block. DuckDB can evict it to a temporary file while
	// it isn't pinned.
	auto handle = buffer_manager.Allocate(MEMORY_TAG, &block_manager, false);
	if (block.handle || block.block_id != INVALID_BLOCK) {
		auto source = PinBlock(block);
		memcpy(handle.GetDataMutable(), source.Ptr(), block_manager.GetBlockSize());
	} else {
		memset(handle.GetDataMutable(), 0, block_manager.GetBlockSize());
	}
	block.handle = handle.GetBlockHandle();
	block.dirty = true;
	return handle;
}

data_ptr_t DuckngaIndexStorage::GetChunkData(BufferHandle &handle, idx_t chunk) const {
	return handle.GetDataMutable() + (chunk % CHUNKS_PER_BLOCK) * chunk_size;
}

} // namespace duckdb
