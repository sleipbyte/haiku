/*
 * Copyright 2022, Raghav Sharma, raghavself28@gmail.com
 * Copyright 2020, Shubham Bhagat, shubhambhagat111@yahoo.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */


#include "LeafDirectory.h"

#include "Utility.h"
#include "VerifyHeader.h"


LeafDirectory::LeafDirectory(Inode* inode)
	:
	fInode(inode),
	fOffset(0),
	fDataBuffer(NULL),
	fLeafBuffer(NULL),
	fCurDataBlockNumber(-1),
	fLeafEntries(0)
{
}


LeafDirectory::~LeafDirectory()
{
	delete[] fDataBuffer;
	delete[] fLeafBuffer;
}


status_t
LeafDirectory::_FillBuffer()
{
	status_t status;
	if (fDataBuffer == NULL) { // Allocate memory for data buffer if not already
		fDataBuffer = new(std::nothrow) char[fInode->DirBlockSize()];
		if (fDataBuffer == NULL)
			return B_NO_MEMORY;
	}

	if (fLeafBuffer != NULL) // Leaf Block is already initialised
		return B_OK;

	fLeafBuffer = new(std::nothrow) char[fInode->DirBlockSize()];
	if (fLeafBuffer == NULL)
		return B_NO_MEMORY;

	/*
	 * For leaf directories there is only single leaf block
	 * which is used for storing hashes for quick lookup of
	 * entries which may expand multiple data blocks.
	 * So we can read entire leaf block once and use it throughout
	 * this directory lifecycle.
	 */
	status = fInode->GetDirBlockBuffer(fLeafBuffer, XFS_DIR2_LEAF_OFFSET);
	if (status != B_OK)
		return status;

	ExtentMapEntry entry;
	if (!fInode->GetDataExtent()->Search(XFS_DIR2_LEAF_OFFSET / fInode->BlockSize(), &entry)) {
		ERROR("LeafDirectory::Init(): Invalid leaf block");
		return B_BAD_VALUE;
	}

	LeafHeader* leafHeader = LeafHeader::Create(fInode, fLeafBuffer);
	if (leafHeader == NULL)
		return B_NO_MEMORY;
	if (!VerifyHeader<LeafHeader>(leafHeader, fLeafBuffer, fInode, 0, &entry, XFS_DIR_LEAF)) {
		ERROR("LeafDirectory::Init(): Invalid leaf block");
		status = B_BAD_VALUE;
	}
	fLeafEntries = leafHeader->Count();
	delete leafHeader;

	return status;
}


LeafEntry*
LeafDirectory::_FirstLeaf()
{
	TRACE("LeafDirectory::FirstLeaf\n");
	return (LeafEntry*)((char*)fLeafBuffer + LeafHeader::Size(fInode));
}


int
LeafDirectory::_EntrySize(int len) const
{
	int entrySize = sizeof(xfs_ino_t) + sizeof(uint8) + len + sizeof(uint16);
		// uint16 is for the tag
	if (fInode->HasFileTypeField())
		entrySize += sizeof(uint8);

	return (entrySize + 7) & -8;
		// rounding off to closest multiple of 8
}


status_t
LeafDirectory::Rewind()
{
	fOffset = 0;
	fCurDataBlockNumber = -1;
	return B_OK;
}


status_t
LeafDirectory::GetNext(char* name, size_t* length, xfs_ino_t* ino)
{
	TRACE("LeafDirectory::GetNext\n");
	status_t status;
	status = _FillBuffer();
	if (status != B_OK)
		return status;

	while (fOffset != XFS_DIR2_LEAF_OFFSET) {
		uint32 blockNoFromAddress = BLOCKNO_FROM_ADDRESS(fOffset, fInode->GetVolume());
		TRACE("fOffset:(%" B_PRIu32 "), blockNoFromAddress:(%" B_PRIu32 ")\n",
			fOffset, blockNoFromAddress);

		if (fCurDataBlockNumber != blockNoFromAddress) {
			status = fInode->GetDirBlockBuffer(fDataBuffer, fOffset);
			if (status == B_BAD_INDEX)
				break; // We reached end of data blocks to read
			if (status != B_OK)
				return status;
			fOffset += DataHeader::Size(fInode);
			fCurDataBlockNumber = blockNoFromAddress;
		}

		uint32 offsetInCurrentBlock = BLOCKOFFSET_FROM_ADDRESS(fOffset, fInode);

		UnusedEntry* unusedEntry = (UnusedEntry*)(fDataBuffer + offsetInCurrentBlock);

		if (B_BENDIAN_TO_HOST_INT16(unusedEntry->freetag) == DIR2_FREE_TAG) {
			TRACE("Unused entry found\n");
			fOffset = fOffset + B_BENDIAN_TO_HOST_INT16(unusedEntry->length);
			continue;
		}

		DataEntry* dataEntry = (DataEntry*)(fDataBuffer + offsetInCurrentBlock);

		if ((size_t)(dataEntry->namelen + 1) >= *length)
			return B_BUFFER_OVERFLOW;

		fOffset = fOffset + _EntrySize(dataEntry->namelen);
		memcpy(name, dataEntry->name, dataEntry->namelen);
		name[dataEntry->namelen] = '\0';
		*length = dataEntry->namelen;
		*ino = B_BENDIAN_TO_HOST_INT64(dataEntry->inumber);

		TRACE("Entry found. Name: (%s), Length: (%" B_PRIuSIZE "),ino: (%" B_PRIu64 ")\n",
			name, *length, *ino);
		return B_OK;
	}

	return B_ENTRY_NOT_FOUND;
}


status_t
LeafDirectory::Lookup(const char* name, size_t length, xfs_ino_t* ino)
{
	TRACE("LeafDirectory: Lookup\n");
	TRACE("Name: %s\n", name);
	uint32 hashValueOfRequest = hashfunction(name, length);
	TRACE("Hashval:(%" B_PRIu32 ")\n", hashValueOfRequest);

	status_t status;
	status = _FillBuffer();
	if (status != B_OK)
		return status;

	LeafEntry* leafEntry = _FirstLeaf();

	int left = 0;
	int right = fLeafEntries - 1;

	hashLowerBound<LeafEntry>(leafEntry, left, right, hashValueOfRequest);

	while (B_BENDIAN_TO_HOST_INT32(leafEntry[left].hashval)
			== hashValueOfRequest) {

		uint32 address = B_BENDIAN_TO_HOST_INT32(leafEntry[left].address);
		if (address == 0) {
			left++;
			continue;
		}

		uint32 dataBlockNumber = BLOCKNO_FROM_ADDRESS(address * 8, fInode->GetVolume());
		uint32 offset = BLOCKOFFSET_FROM_ADDRESS(address * 8, fInode);

		TRACE("DataBlockNumber:(%" B_PRIu32 "), offset:(%" B_PRIu32 ")\n",
			dataBlockNumber, offset);
		if (dataBlockNumber != fCurDataBlockNumber) {
			status = fInode->GetDirBlockBuffer(fDataBuffer,
				dataBlockNumber * fInode->DirBlockSize());
			fCurDataBlockNumber = dataBlockNumber;
			if (status != B_OK)
				return status;
		}

		DataEntry* entry = (DataEntry*)(fDataBuffer + offset);

		if (xfs_name_comp(name, length, entry->name, entry->namelen)) {
			*ino = B_BENDIAN_TO_HOST_INT64(entry->inumber);
			TRACE("ino:(%" B_PRIu64 ")\n", *ino);
			return B_OK;
		}
		left++;
	}

	return B_ENTRY_NOT_FOUND;
}


LeafHeader::~LeafHeader()
{
}


/*
	First see which type of directory we reading then
	return magic number as per Inode Version.
*/
uint32
LeafHeader::ExpectedMagic(int8 WhichDirectory, Inode* inode)
{
	if (WhichDirectory == XFS_DIR_LEAF) {
		if (inode->Version() == 1 || inode->Version() == 2)
			return V4_LEAF_HEADER_MAGIC;
		else
			return V5_LEAF_HEADER_MAGIC;
	} else {
		if (inode->Version() == 1 || inode->Version() == 2)
			return XFS_DIR2_LEAFN_MAGIC;
		else
			return XFS_DIR3_LEAFN_MAGIC;
	}
}


uint32
LeafHeader::CRCOffset()
{
	return offsetof(LeafHeaderV5::OnDiskData, info.crc);
}


LeafHeader*
LeafHeader::Create(Inode* inode, const char* buffer)
{
	if (inode->Version() == 1 || inode->Version() == 2) {
		LeafHeaderV4* header = new (std::nothrow) LeafHeaderV4(buffer);
		return header;
	} else {
		LeafHeaderV5* header = new (std::nothrow) LeafHeaderV5(buffer);
		return header;
	}
}


/*
	This Function returns Actual size of leaf header
	in all forms of directory.
	Never use sizeof() operator because we now have
	vtable as well and it will give wrong results
*/
uint32
LeafHeader::Size(Inode* inode)
{
	if (inode->Version() == 1 || inode->Version() == 2)
		return sizeof(LeafHeaderV4::OnDiskData);
	else
		return sizeof(LeafHeaderV5::OnDiskData);
}


void
LeafHeaderV4::SwapEndian()
{
	fData.info.forw		=	B_BENDIAN_TO_HOST_INT32(fData.info.forw);
	fData.info.back		=	B_BENDIAN_TO_HOST_INT32(fData.info.back);
	fData.info.magic	= 	B_BENDIAN_TO_HOST_INT16(fData.info.magic);
	fData.info.pad		=	B_BENDIAN_TO_HOST_INT16(fData.info.pad);
	fData.count			=	B_BENDIAN_TO_HOST_INT16(fData.count);
	fData.stale			=	B_BENDIAN_TO_HOST_INT16(fData.stale);
}


LeafHeaderV4::LeafHeaderV4(const char* buffer)
{
	memcpy(&fData, buffer, sizeof(fData));
	SwapEndian();
}


LeafHeaderV4::~LeafHeaderV4()
{
}


uint16
LeafHeaderV4::Magic()
{
	return fData.info.magic;
}


uint64
LeafHeaderV4::Blockno()
{
	return B_BAD_VALUE;
}


uint64
LeafHeaderV4::Lsn()
{
	return B_BAD_VALUE;
}


uint64
LeafHeaderV4::Owner()
{
	return B_BAD_VALUE;
}


const uuid_t&
LeafHeaderV4::Uuid()
{
	static uuid_t nullUuid = {0};
	return nullUuid;
}


uint16
LeafHeaderV4::Count()
{
	return fData.count;
}


uint32
LeafHeaderV4::Forw()
{
	return fData.info.forw;
}


void
LeafHeaderV5::SwapEndian()
{
	fData.info.forw		=	B_BENDIAN_TO_HOST_INT32(fData.info.forw);
	fData.info.back		=	B_BENDIAN_TO_HOST_INT32(fData.info.back);
	fData.info.magic	= 	B_BENDIAN_TO_HOST_INT16(fData.info.magic);
	fData.info.pad		=	B_BENDIAN_TO_HOST_INT16(fData.info.pad);
	fData.info.blkno	=	B_BENDIAN_TO_HOST_INT64(fData.info.blkno);
	fData.info.lsn		=	B_BENDIAN_TO_HOST_INT64(fData.info.lsn);
	fData.info.owner	=	B_BENDIAN_TO_HOST_INT64(fData.info.owner);
	fData.count			=	B_BENDIAN_TO_HOST_INT16(fData.count);
	fData.stale			=	B_BENDIAN_TO_HOST_INT16(fData.stale);
	fData.pad			=	B_BENDIAN_TO_HOST_INT32(fData.pad);
}


LeafHeaderV5::LeafHeaderV5(const char* buffer)
{
	memcpy(&fData, buffer, sizeof(fData));
	SwapEndian();
}


LeafHeaderV5::~LeafHeaderV5()
{
}


uint16
LeafHeaderV5::Magic()
{
	return fData.info.magic;
}


uint64
LeafHeaderV5::Blockno()
{
	return fData.info.blkno;
}


uint64
LeafHeaderV5::Lsn()
{
	return fData.info.lsn;
}


uint64
LeafHeaderV5::Owner()
{
	return fData.info.owner;
}


const uuid_t&
LeafHeaderV5::Uuid()
{
	return fData.info.uuid;
}


uint16
LeafHeaderV5::Count()
{
	return fData.count;
}


uint32
LeafHeaderV5::Forw()
{
	return fData.info.forw;
}