/*
 * Copyright 2022, Raghav Sharma, raghavself28@gmail.com
 * Distributed under the terms of the MIT License.
 */


#include "Symlink.h"

#include "VerifyHeader.h"


Symlink::Symlink(Inode* inode)
	:
	fInode(inode)
{
}


Symlink::~Symlink()
{
}


status_t
Symlink::_ReadLocalLink(off_t pos, char* buffer, size_t* _length)
{
	// All symlinks contents are inside inode itself

	size_t lengthToRead = fInode->Size();

	if (*_length < lengthToRead)
		lengthToRead = *_length;

	char* offset = (char*)(DIR_DFORK_PTR(fInode->Buffer(), fInode->CoreInodeSize()));

	memcpy(buffer, offset, lengthToRead);

	*_length = fInode->Size();

	return B_OK;

}


status_t
Symlink::_ReadExtentLink(off_t pos, char* buffer, size_t* _length)
{
	uint32 offset = 0;
	xfs_fileoff_t logicalBlock = 0;
	for (xfs_extnum_t i = 0; i < fInode->DataExtentsCount(); i++) {
			// Max DataExtentCount will be 2
		ExtentMapEntry entry;
		if (!fInode->GetDataExtent()->Search(logicalBlock, &entry)) {
			ERROR("Symlink::_ReadExtentLink: Invalid symlink");
			return B_BAD_VALUE;
		}

		ssize_t len = entry.br_blockcount * fInode->BlockSize();
		char* symlinkBuffer = new(std::nothrow) char[len];
		if (symlinkBuffer == NULL)
			return B_NO_MEMORY;
		ArrayDeleter<char> symlinkBufferDeleter(symlinkBuffer);

		uint64 readPos = fInode->FileSystemBlockToAddr(entry.br_startblock);
		if (read_pos(fInode->GetVolume()->Device(), readPos, symlinkBuffer, len) != len) {
			ERROR("Symlink::_ReadExtentLink: IO ERROR");
			return B_IO_ERROR;
		}

		uint32 startOffset = 0;
		size_t lengthToRead = len;

		// If it is Version 5 xfs then we have Symlink header
		if (fInode->Version() == 3) {
			SymlinkHeader* header = (SymlinkHeader*)symlinkBuffer;
			if (!VerifyHeader<SymlinkHeader>(header, symlinkBuffer, fInode, 0, &entry, 0)) {
				ERROR("Symlink::_ReadExtentLink: Invalid symlink buffer");
				return B_BAD_VALUE;
			}
			startOffset += sizeof(SymlinkHeader);
			lengthToRead -= sizeof(SymlinkHeader);
		}

		if (*_length < lengthToRead)
			lengthToRead = *_length;

		memcpy(buffer + offset, symlinkBuffer + startOffset, lengthToRead);

		offset += lengthToRead;
		logicalBlock = entry.br_startblock + entry.br_blockcount;
		*_length -= lengthToRead;
	}

	*_length = fInode->Size();
		// Set buffer length to symlink size even if we didn't read complete data into buffer

	return B_OK;
}


status_t
Symlink::ReadLink(off_t pos, char* buffer, size_t* _length)
{
	switch (fInode->Format()) {
		case XFS_DINODE_FMT_LOCAL:
			return _ReadLocalLink(pos, buffer, _length);
		case XFS_DINODE_FMT_EXTENTS:
			return _ReadExtentLink(pos, buffer, _length);
		default:
			return B_BAD_VALUE;
	}
}