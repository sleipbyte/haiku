/*
 * Copyright 2020, Shubham Bhagat, shubhambhagat111@yahoo.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */


#include "NodeDirectory.h"

#include "Utility.h"
#include "VerifyHeader.h"


NodeDirectory::NodeDirectory(Inode* inode)
	:
	fInode(inode),
	fOffset(0),
	fDataBuffer(NULL),
	fLeafBuffer(NULL),
	fCurDataBlockNumber(-1)
{
}


NodeDirectory::~NodeDirectory()
{
	delete[] fDataBuffer;
	delete[] fLeafBuffer;
}


status_t
NodeDirectory::_FillBuffer()
{
	if (fDataBuffer == NULL) {
		fDataBuffer = new(std::nothrow) char[fInode->DirBlockSize()];
		if (fDataBuffer == NULL)
			return B_NO_MEMORY;
	}

	if (fLeafBuffer == NULL) {
		fLeafBuffer = new(std::nothrow) char[fInode->DirBlockSize()];
		if (fLeafBuffer == NULL)
			return B_NO_MEMORY;
	}

	return B_OK;
}


int
NodeDirectory::_EntrySize(int len) const
{
	int entrySize = sizeof(xfs_ino_t) + sizeof(uint8) + len + sizeof(uint16);
			// uint16 is for the tag
	if (fInode->HasFileTypeField())
		entrySize += sizeof(uint8);

	return ROUNDUP(entrySize, 8);
			// rounding off to closest multiple of 8
}


status_t
NodeDirectory::Rewind()
{
	fOffset = 0;
	fCurDataBlockNumber = -1;
	return B_OK;
}


status_t
NodeDirectory::GetNext(char* name, size_t* length, xfs_ino_t* ino)
{
	TRACE("NodeDirectory::GetNext\n");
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
NodeDirectory::Lookup(const char* name, size_t length, xfs_ino_t* ino)
{
	TRACE("NodeDirectory: Lookup\n");
	TRACE("Name: %s\n", name);
	uint32 hashValueOfRequest = hashfunction(name, length);
	TRACE("Hashval:(%" B_PRIu32 ")\n", hashValueOfRequest);

	status_t status;
	status = _FillBuffer();
	if (status != B_OK)
		return status;
	uint64 dirOffset = XFS_DIR2_LEAF_OFFSET;
	// Starting from root go to the first leaf which contains hash >= hashValueOfRequest
	while (1) { // Maximum supported level is 5 in xfs
		status = fInode->GetDirBlockBuffer(fLeafBuffer, dirOffset);
		if (status != B_OK)
			return status;
		BlockInfo* info = (BlockInfo*)(fLeafBuffer);
		uint16 magic = B_BENDIAN_TO_HOST_INT16(info->magic);
		if (magic == XFS_DIR2_LEAFN_MAGIC || magic == XFS_DIR3_LEAFN_MAGIC)
			break; // We reached the leaf

		NodeHeader* nodeHeader = NodeHeader::Create(fInode, fLeafBuffer);
		if (nodeHeader == NULL)
			return B_NO_MEMORY;
		NodeEntry* nodeEntry = (NodeEntry*)((char*)fLeafBuffer + NodeHeader::Size(fInode));
		int left = 0;
		int right = nodeHeader->Count() - 1;
		delete nodeHeader;

		hashLowerBound<NodeEntry>(nodeEntry, left, right, hashValueOfRequest);
		dirOffset = 1LL * B_BENDIAN_TO_HOST_INT32(nodeEntry[left].before) * fInode->BlockSize();
	}

	// We are at the leaf block, traverse leaf blocks as long as we match the hash
	while (1) {
		LeafHeader* leafHeader = LeafHeader::Create(fInode, fLeafBuffer);
		LeafEntry* leafEntry = (LeafEntry*)((char*)fLeafBuffer + LeafHeader::Size(fInode));
		int leafEntries = leafHeader->Count();
		int forwardBlock = leafHeader->Forw();
		int left = 0;
		int right = leafEntries - 1;
		delete leafHeader;

		hashLowerBound<LeafEntry>(leafEntry, left, right, hashValueOfRequest);

		while (B_BENDIAN_TO_HOST_INT32(leafEntry[left].hashval)
			== hashValueOfRequest && left <= right) {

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

		/*
		 * If we reached the end of block and last entry has hash equals to
		 * requested hash we need to read the next leaf buffer to continue
		 * our search.
		 */
		if (left == leafEntries
			&& B_BENDIAN_TO_HOST_INT32(leafEntry[left - 1].hashval) == hashValueOfRequest
			&& forwardBlock != 0) {
			
			status = fInode->GetDirBlockBuffer(fLeafBuffer, forwardBlock * fInode->BlockSize());
			if (status != B_OK)
				return status;
		} else
			break;
	}

	return B_ENTRY_NOT_FOUND;
}


NodeHeader::~NodeHeader()
{
}


/*
	In NodeHeader we have same magic number for all forms of
	directory so return magic number as per Inode Version.
*/
uint32
NodeHeader::ExpectedMagic(int8 WhichDirectory, Inode* inode)
{
	if (inode->Version() == 1 || inode->Version() == 2)
		return XFS_DA_NODE_MAGIC;
	else
		return XFS_DA3_NODE_MAGIC;
}


uint32
NodeHeader::CRCOffset()
{
	return offsetof(NodeHeaderV5::OnDiskData, info.crc);
}


NodeHeader*
NodeHeader::Create(Inode* inode, const char* buffer)
{
	if (inode->Version() == 1 || inode->Version() == 2) {
		NodeHeaderV4* header = new (std::nothrow) NodeHeaderV4(buffer);
		return header;
	} else {
		NodeHeaderV5* header = new (std::nothrow) NodeHeaderV5(buffer);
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
NodeHeader::Size(Inode* inode)
{
	if (inode->Version() == 1 || inode->Version() == 2)
		return sizeof(NodeHeaderV4::OnDiskData);
	else
		return sizeof(NodeHeaderV5::OnDiskData);
}


void
NodeHeaderV4::SwapEndian()
{
	fData.info.forw	=	B_BENDIAN_TO_HOST_INT32(fData.info.forw);
	fData.info.back	=	B_BENDIAN_TO_HOST_INT32(fData.info.back);
	fData.info.magic	= 	B_BENDIAN_TO_HOST_INT16(fData.info.magic);
	fData.info.pad	=	B_BENDIAN_TO_HOST_INT16(fData.info.pad);
	fData.count		=	B_BENDIAN_TO_HOST_INT16(fData.count);
	fData.level		=	B_BENDIAN_TO_HOST_INT16(fData.level);
}


NodeHeaderV4::NodeHeaderV4(const char* buffer)
{
	uint32 offset = 0;

	fData.info = *(BlockInfo*)(buffer + offset);
	offset += sizeof(BlockInfo);

	fData.count = *(uint16*)(buffer + offset);
	offset += sizeof(uint16);

	fData.level = *(uint16*)(buffer + offset);

	SwapEndian();
}


NodeHeaderV4::~NodeHeaderV4()
{
}


uint16
NodeHeaderV4::Magic()
{
	return fData.info.magic;
}


uint64
NodeHeaderV4::Blockno()
{
	return B_BAD_VALUE;
}


uint64
NodeHeaderV4::Lsn()
{
	return B_BAD_VALUE;
}


uint64
NodeHeaderV4::Owner()
{
	return B_BAD_VALUE;
}


const uuid_t&
NodeHeaderV4::Uuid()
{
	static uuid_t nullUuid = {0};
	return nullUuid;
}


uint16
NodeHeaderV4::Count()
{
	return fData.count;
}


void
NodeHeaderV5::SwapEndian()
{
	fData.info.forw		=	B_BENDIAN_TO_HOST_INT32(fData.info.forw);
	fData.info.back		=	B_BENDIAN_TO_HOST_INT32(fData.info.back);
	fData.info.magic	= 	B_BENDIAN_TO_HOST_INT16(fData.info.magic);
	fData.info.pad		=	B_BENDIAN_TO_HOST_INT16(fData.info.pad);
	fData.info.blkno	=	B_BENDIAN_TO_HOST_INT64(fData.info.blkno);
	fData.info.lsn		=	B_BENDIAN_TO_HOST_INT64(fData.info.lsn);
	fData.info.owner	=	B_BENDIAN_TO_HOST_INT64(fData.info.owner);
	fData.count			=	B_BENDIAN_TO_HOST_INT16(fData.count);
	fData.level			=	B_BENDIAN_TO_HOST_INT16(fData.level);
	fData.pad32			=	B_BENDIAN_TO_HOST_INT32(fData.pad32);
}


NodeHeaderV5::NodeHeaderV5(const char* buffer)
{
	memcpy(&fData, buffer, sizeof(fData));
	SwapEndian();
}


NodeHeaderV5::~NodeHeaderV5()
{
}


uint16
NodeHeaderV5::Magic()
{
	return fData.info.magic;
}


uint64
NodeHeaderV5::Blockno()
{
	return fData.info.blkno;
}


uint64
NodeHeaderV5::Lsn()
{
	return fData.info.lsn;
}


uint64
NodeHeaderV5::Owner()
{
	return fData.info.owner;
}


const uuid_t&
NodeHeaderV5::Uuid()
{
	return fData.info.uuid;
}


uint16
NodeHeaderV5::Count()
{
	return fData.count;
}
