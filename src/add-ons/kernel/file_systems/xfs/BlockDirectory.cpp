/*
 * Copyright 2022, Raghav Sharma, raghavself28@gmail.com
 * Copyright 2020, Shubham Bhagat, shubhambhagat111@yahoo.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */


#include "BlockDirectory.h"

#include "Utility.h"
#include "VerifyHeader.h"


BlockDirectory::BlockDirectory(Inode* inode)
	:
	fInode(inode),
	fBlockBuffer(NULL)
{
	fOffset = DataHeader::Size(inode);
		// Start offset of entries in directory block
}


BlockDirectory::~BlockDirectory()
{
	delete[] fBlockBuffer;
}


status_t
BlockDirectory::_FillBuffer()
{
	if (fBlockBuffer != NULL) // Block is already initialised
		return B_OK;

	fBlockBuffer = new(std::nothrow) char[fInode->DirBlockSize()];
	if (fBlockBuffer == NULL)
		return B_NO_MEMORY;

	status_t status = fInode->GetDirBlockBuffer(fBlockBuffer, XFS_DIR2_DATA_OFFSET);
	if (status != B_OK)
		return status;

	ExtentMapEntry entry;
	if (!fInode->GetDataExtent()->Search(XFS_DIR2_DATA_OFFSET / fInode->BlockSize(), &entry)) {
		ERROR("BlockDirectory:Init(): Invalid directory block");
		return B_BAD_VALUE;
	}

	DataHeader* header = DataHeader::Create(fInode, fBlockBuffer);
	if (header == NULL)
		return B_NO_MEMORY;

	if (!VerifyHeader<DataHeader>(header, fBlockBuffer, fInode, 0, &entry, XFS_DIR_BLOCK)) {
		status = B_BAD_VALUE;
		ERROR("BlockDirectory:Init(): Bad Block!\n");
	}

	delete header;
	return status;
}


BlockTail*
BlockDirectory::_GetBlockTail()
{
	return (BlockTail*)
		(fBlockBuffer + fInode->DirBlockSize() - sizeof(BlockTail));
}


LeafEntry*
BlockDirectory::_BlockFirstLeaf(BlockTail* tail)
{
	return (LeafEntry*)tail - B_BENDIAN_TO_HOST_INT32(tail->count);
}


int
BlockDirectory::_EntrySize(int len) const
{
	int entrySize = sizeof(xfs_ino_t) + sizeof(uint8) + len + sizeof(uint16);
			// uint16 is for the tag
	if (fInode->HasFileTypeField())
		entrySize += sizeof(uint8);

	return (entrySize + 7) & -8;
			// rounding off to closest multiple of 8
}


status_t
BlockDirectory::Rewind()
{
	fOffset = DataHeader::Size(fInode);
		// Start offset of entries in directory block
	return B_OK;
}


status_t
BlockDirectory::GetNext(char* name, size_t* length, xfs_ino_t* ino)
{
	TRACE("BlockDirectory::GetNext\n");
	status_t status;
	status = _FillBuffer();
	if (status != B_OK)
		return status;

	int numberOfEntries = B_BENDIAN_TO_HOST_INT32(_GetBlockTail()->count);
	TRACE("numberOfEntries:(%" B_PRId32 ")\n", numberOfEntries);

	int endOffset = fInode->DirBlockSize() - sizeof(BlockTail) - numberOfEntries * 8;

	for (int off = fOffset; off < endOffset;) {
		// First check if this is unused entry
		UnusedEntry* unusedEntry = (UnusedEntry*)(fBlockBuffer + off);
		if (B_BENDIAN_TO_HOST_INT16(unusedEntry->freetag) == DIR2_FREE_TAG) {
			TRACE("Unused entry found\n");
			off += B_BENDIAN_TO_HOST_INT16(unusedEntry->length);
			continue;
		}

		DataEntry* dataEntry = (DataEntry*)(fBlockBuffer + off);

		if ((size_t)(dataEntry->namelen + 1) >= *length)
				return B_BUFFER_OVERFLOW;

		fOffset = off + _EntrySize(dataEntry->namelen);
		memcpy(name, dataEntry->name, dataEntry->namelen);
		name[dataEntry->namelen] = '\0';
		*length = dataEntry->namelen;
		*ino = B_BENDIAN_TO_HOST_INT64(dataEntry->inumber);

		TRACE("Entry found. Name: (%s), Length: (%" B_PRIuSIZE "),ino: (%" B_PRIu64 ")\n", name,
			*length, *ino);
		return B_OK;
	}

	return B_ENTRY_NOT_FOUND;
}


status_t
BlockDirectory::Lookup(const char* name, size_t length, xfs_ino_t* ino)
{
	TRACE("BlockDirectory: Lookup\n");
	TRACE("Name: %s\n", name);
	uint32 hashValueOfRequest = hashfunction(name, length);
	TRACE("Hashval:(%" B_PRIu32 ")\n", hashValueOfRequest);
	status_t status;
	status = _FillBuffer();
	if (status != B_OK)
		return status;
	BlockTail* blockTail = _GetBlockTail();
	LeafEntry* leafEntry = _BlockFirstLeaf(blockTail);

	int numberOfLeafEntries = B_BENDIAN_TO_HOST_INT32(blockTail->count);
	int left = 0;
	int right = numberOfLeafEntries - 1;

	hashLowerBound<LeafEntry>(leafEntry, left, right, hashValueOfRequest);

	while (B_BENDIAN_TO_HOST_INT32(leafEntry[left].hashval)
			== hashValueOfRequest) {

		uint32 address = B_BENDIAN_TO_HOST_INT32(leafEntry[left].address);
		if (address == 0) {
			left++;
			continue;
		}

		uint32 offset = BLOCKOFFSET_FROM_ADDRESS(address * 8, fInode);
		TRACE("offset:(%" B_PRIu32 ")\n", offset);
		DataEntry* entry = (DataEntry*)(fBlockBuffer + offset);

		if (xfs_name_comp(name, length, entry->name, entry->namelen)) {
			*ino = B_BENDIAN_TO_HOST_INT64(entry->inumber);
			TRACE("ino:(%" B_PRIu64 ")\n", *ino);
			return B_OK;
		}
		left++;
	}

	return B_ENTRY_NOT_FOUND;
}


DataHeader::~DataHeader()
{
}


/*
	First see which type of directory we reading then
	return magic number as per Inode Version.
*/
uint32
DataHeader::ExpectedMagic(int8 WhichDirectory, Inode* inode)
{
	if (WhichDirectory == XFS_DIR_BLOCK) {
		if (inode->Version() == 1 || inode->Version() == 2)
			return DIR2_BLOCK_HEADER_MAGIC;
		else
			return DIR3_BLOCK_HEADER_MAGIC;
	} else {
		if (inode->Version() == 1 || inode->Version() == 2)
			return V4_DATA_HEADER_MAGIC;
		else
			return V5_DATA_HEADER_MAGIC;
	}
}


uint32
DataHeader::CRCOffset()
{
	return offsetof(DataHeaderV5::OnDiskData, crc);
}


DataHeader*
DataHeader::Create(Inode* inode, const char* buffer)
{
	if (inode->Version() == 1 || inode->Version() == 2) {
		DataHeaderV4* header = new (std::nothrow) DataHeaderV4(buffer);
		return header;
	} else {
		DataHeaderV5* header = new (std::nothrow) DataHeaderV5(buffer);
		return header;
	}
}


/*
	This Function returns Actual size of data header
	in all forms of directory.
	Never use sizeof() operator because we now have
	vtable as well and it will give wrong results
*/
uint32
DataHeader::Size(Inode* inode)
{
	if (inode->Version() == 1 || inode->Version() == 2)
		return sizeof(DataHeaderV4::OnDiskData);
	else
		return sizeof(DataHeaderV5::OnDiskData);
}


void
DataHeaderV4::_SwapEndian()
{
	fData.magic = (B_BENDIAN_TO_HOST_INT32(fData.magic));
}


DataHeaderV4::DataHeaderV4(const char* buffer)
{
	memcpy(&fData, buffer, sizeof(fData));
	_SwapEndian();
}


DataHeaderV4::~DataHeaderV4()
{
}


uint32
DataHeaderV4::Magic()
{
	return fData.magic;
}


uint64
DataHeaderV4::Blockno()
{
	return B_BAD_VALUE;
}


uint64
DataHeaderV4::Lsn()
{
	return B_BAD_VALUE;
}


uint64
DataHeaderV4::Owner()
{
	return B_BAD_VALUE;
}


const uuid_t&
DataHeaderV4::Uuid()
{
	static uuid_t nullUuid;
	return nullUuid;
}


void
DataHeaderV5::_SwapEndian()
{
	fData.magic	=	B_BENDIAN_TO_HOST_INT32(fData.magic);
	fData.blkno	=	B_BENDIAN_TO_HOST_INT64(fData.blkno);
	fData.lsn	=	B_BENDIAN_TO_HOST_INT64(fData.lsn);
	fData.owner	=	B_BENDIAN_TO_HOST_INT64(fData.owner);
	fData.pad	=	B_BENDIAN_TO_HOST_INT32(fData.pad);
}


DataHeaderV5::DataHeaderV5(const char* buffer)
{
	memcpy(&fData, buffer, sizeof(fData));
	_SwapEndian();
}


DataHeaderV5::~DataHeaderV5()
{
}


uint32
DataHeaderV5::Magic()
{
	return fData.magic;
}


uint64
DataHeaderV5::Blockno()
{
	return fData.blkno;
}


uint64
DataHeaderV5::Lsn()
{
	return fData.lsn;
}


uint64
DataHeaderV5::Owner()
{
	return fData.owner;
}


const uuid_t&
DataHeaderV5::Uuid()
{
	return fData.uuid;
}