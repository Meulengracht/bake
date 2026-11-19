/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 * 
 */

#include <chef/platform.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <vlog.h>

#include "api.h"
#include "private.h"

#define __MIN(a, b) (((a) < (b)) ? (a) : (b))
#define __BUCKET_SECTOR(b) ((mfs->reserved_sector_count) + ((uint64_t)(b) * mfs->bucket_size))

static uint8_t* __new_buffer(struct mfs* mfs, uint32_t sectorCount)
{
    uint8_t* buffer;

    buffer = calloc(sectorCount, mfs->bytes_per_sector);
    if (buffer == NULL) {
        VLOG_FATAL("mfs", "__new_buffer: could not allocate memory for sectors\n");
    }
    return buffer;
}

static int __fill_bucket_chain(struct mfs* mfs, uint32_t bucket, uint32_t bucketLength, const uint8_t* data, size_t length)
{
    uint32_t bucketLengthItr = bucketLength;
    uint32_t bucketPtr = bucket;
    uint64_t index = 0;
    int      status;

    // Iterate through the data and write it to the buckets
    while (index < length) {
        uint8_t* buffer = __new_buffer(mfs, mfs->bucket_size * bucketLengthItr);
        size_t   bufferLength = mfs->bucket_size * bucketLengthItr * mfs->bytes_per_sector;

        memcpy(buffer, &data[index], __MIN(bufferLength, length - index));
        index += bufferLength;

        status = mfs->ops.write(__BUCKET_SECTOR(bucketPtr), buffer, mfs->bucket_size * bucketLengthItr, mfs->ops.op_context);
        free(buffer);
        if (status) {
            VLOG_ERROR("mfs", "__fill_bucket_chain: failed to write bucket data\n");
            return status;
        }

        // Get next bucket cluster for writing
        bucketPtr = mfs_bucket_map_bucket_info(mfs->map, bucketPtr, &bucketLengthItr);
        if (bucketPtr == MFS_ENDOFCHAIN) {
            break;
        }

        // Get length of new bucket
        (void)mfs_bucket_map_bucket_info(mfs->map, bucketPtr, &bucketLengthItr);
    }
    return 0;
}

static uint8_t* __read_sector(struct mfs* mfs, uint64_t sector, uint32_t count)
{
    uint8_t* buffer;
    int      status;

    buffer = malloc(count * mfs->bytes_per_sector);
    if (buffer == NULL) {
        VLOG_FATAL("mfs-bucket-map", "__read_sector: failed to allocate memory for buffer\n");
    }

    status = mfs->ops.read(sector, (uint8_t*)buffer, count, mfs->ops.op_context);
    if (status) {
        VLOG_FATAL("mfs-bucket-map", "__read_sector: failed to read sector\n");
    }
    return buffer;
}

static uint32_t __get_last_bucket(struct mfs* mfs, uint32_t start)
{
    uint32_t bucketPtr = start;
    uint32_t bucketPrevPtr = MFS_ENDOFCHAIN;
    uint32_t bucketLength = 0;
    while (bucketPtr != MFS_ENDOFCHAIN) {
        bucketPrevPtr = bucketPtr;
        bucketPtr = mfs_bucket_map_bucket_info(mfs->map, bucketPtr, &bucketLength);
    }
    return bucketPrevPtr;
}

static int __ensure_bucket_space(struct mfs* mfs, struct mfs_record* record, uint64_t size)
{
    uint32_t initialBucketSize = 0;
    uint32_t bucketAllocation;
    uint64_t sectorCount;
    uint32_t bucketCount;
    uint32_t finalBucket;

    if (size <= record->allocated_size) {
        return 0;
    }

    // calculate only the difference in allocation size
    sectorCount = (size - record->allocated_size) / mfs->bytes_per_sector;
    if (((size - record->allocated_size) % mfs->bytes_per_sector) > 0)
        sectorCount++;
    bucketCount = (uint32_t)(sectorCount / mfs->bucket_size);
    if ((sectorCount % mfs->bucket_size) > 0)
        bucketCount++;

    VLOG_DEBUG("mfs", "__ensure_bucket_space: allocating %u buckets\n", bucketCount);
   
    bucketAllocation = mfs_bucket_map_allocate(mfs->map, bucketCount, &initialBucketSize);
    if (bucketAllocation == MFS_ENDOFCHAIN) {
        VLOG_ERROR("mfs", "__ensure_bucket_space: failed to allocate %u buckets\n", bucketCount);
        return -1;
    }
    VLOG_DEBUG("mfs", "__ensure_bucket_space: allocated bucket %u\n", bucketAllocation);

    // Iterate to end of data chain, but keep a pointer to the previous
    finalBucket = __get_last_bucket(mfs, record->bucket);

    // Update the last link to the newly allocated, we only do this if 
    // the previous one was not end of chain (none allocated for record)
    if (finalBucket != MFS_ENDOFCHAIN) {
        mfs_bucket_map_set_bucket_link(mfs->map, finalBucket, bucketAllocation);
    }

    // Update the allocated size in cached
    record->allocated_size += ((uint64_t)bucketCount * mfs->bucket_size * mfs->bytes_per_sector);

    // Initiate the bucket in the record if it was new. The record stores the
    // length of the first run only, the map holds the length of the rest. The
    // allocation can be split over several runs when the free chain is.
    if (record->bucket == MFS_ENDOFCHAIN) {
        record->bucket = bucketAllocation;
        record->bucket_length = initialBucketSize;
    }
    return 0;
}

static char* __safe_path(const char* path)
{
    return strreplace((char*)path, "\\", "/");
}

static int __is_record_used(struct mfs_record* record)
{
    return record->flags & MFS_RECORD_FLAG_INUSE;
}

/**
 * @brief Compares two record names the same way the Vali MFS driver does when it
 *        looks up a path: letters A-Z match regardless of case. Two names that only
 *        differ in case can therefore not be told apart by the driver.
 */
static int __record_names_equal(const char* left, const char* right)
{
    while (*left != '\0' && *right != '\0') {
        if (tolower((unsigned char)*left) != tolower((unsigned char)*right)) {
            return 0;
        }
        left++;
        right++;
    }
    return *left == *right;
}

/**
 * @brief Copies the name of the record at <offset> out of a directory buffer. The
 *        name starts at byte 0x44 of the record (MFS_RECORD_NAME_OFFSET). A name that
 *        fills the whole field has no zero terminator, so the copy stops at the end of
 *        the field.
 */
static char* __record_name(const uint8_t* buffer, uint32_t offset)
{
    const uint8_t* field = &buffer[offset + MFS_RECORD_NAME_OFFSET];
    size_t         length = 0;
    char*          name;

    while (length < MFS_RECORD_NAME_SIZE && field[length] != 0) {
        length++;
    }

    name = malloc(length + 1);
    if (name == NULL) {
        VLOG_FATAL("mfs", "__record_name: could not allocate memory for record name\n");
    }
    memcpy(name, field, length);
    name[length] = '\0';
    return name;
}

/**
 * @brief Parses the record at <offset> of a directory buffer. The returned record
 *        owns its name, release it with __delete_record.
 */
static struct mfs_record* __parse_record(const uint8_t* buffer, uint32_t offset, uint32_t directoryBucket, uint32_t directoryBucketLength)
{
    struct mfs_record* record;

    record = calloc(1, sizeof(struct mfs_record));
    if (record == NULL) {
        VLOG_FATAL("mfs", "__parse_record: could not allocate memory for record\n");
    }

    record->name = __record_name(buffer, offset);
    record->flags = *((uint32_t*)&buffer[offset]);
    record->bucket = *((uint32_t*)&buffer[offset + 4]);
    record->bucket_length = *((uint32_t*)&buffer[offset + 8]);
    record->size = *((uint64_t*)&buffer[offset + 48]);
    record->allocated_size = *((uint64_t*)&buffer[offset + 56]);

    record->directory_bucket = directoryBucket;
    record->directory_length = directoryBucketLength;
    record->directory_index = (uint32_t)(offset / (uint32_t)MFS_RECORDSIZE);
    return record;
}

/**
 * @brief Writes <record> into the record at <offset> of a directory buffer.
 *        Precondition: the name is shorter than MFS_RECORD_NAME_SIZE bytes.
 */
static void __write_record(uint8_t* buffer, uint32_t offset, struct mfs_record* record)
{
    // Clear the whole name field first, so no bytes of a longer, older name are
    // left behind after the zero terminator.
    memset(&buffer[offset + MFS_RECORD_NAME_OFFSET], 0, MFS_RECORD_NAME_SIZE);
    memcpy(&buffer[offset + MFS_RECORD_NAME_OFFSET], record->name, strlen(record->name));

    *((uint32_t*)&buffer[offset]) = record->flags;
    *((uint32_t*)&buffer[offset + 4]) = record->bucket;
    *((uint32_t*)&buffer[offset + 8]) = record->bucket_length;
    *((uint64_t*)&buffer[offset + 48]) = record->size;
    *((uint64_t*)&buffer[offset + 56]) = record->allocated_size;
}

static void __delete_record(struct mfs_record* record)
{
    if (record == NULL) {
        return;
    }

    free((void*)record->name);
    free(record);
}

static struct mfs_record* __find_record(struct mfs* mfs, uint32_t directoryBucket, const char* name)
{
    uint32_t bucketLength  = 0;
    uint32_t currentBucket = directoryBucket;
    for (;;) {
        uint32_t bucketLink   = mfs_bucket_map_bucket_info(mfs->map, currentBucket, &bucketLength);
        uint8_t* bucketBuffer = __read_sector(mfs, __BUCKET_SECTOR(currentBucket), mfs->bucket_size * bucketLength);

        uint32_t bytesToIterate = mfs->bucket_size * mfs->bytes_per_sector * bucketLength;
        for (uint32_t i = 0; i < bytesToIterate; i += MFS_RECORDSIZE) {
            struct mfs_record* record = __parse_record(bucketBuffer, i, currentBucket, bucketLength);
            if (__is_record_used(record) && __record_names_equal(record->name, name)) {
                free(bucketBuffer);
                return record;
            }
            __delete_record(record);
        }
        free(bucketBuffer);

        if (bucketLink == MFS_ENDOFCHAIN) {
            break;
        }
        currentBucket = bucketLink;
    }
    return NULL;
}

static int __initiate_directory_record(struct mfs* mfs, struct mfs_record* record)
{
    uint32_t initialBucketSize = 0;
    uint32_t bucket;
    uint8_t* buffer;
    int      status;

    bucket = mfs_bucket_map_allocate(mfs->map, MFS_EXPANDSIZE, &initialBucketSize);
    if (bucket == MFS_ENDOFCHAIN) {
        VLOG_ERROR("mfs", "__initiate_directory_record: failed to allocate %u buckets for directory\n", MFS_EXPANDSIZE);
        return -1;
    }

    // Wipe the new bucket to zeros
    buffer = __new_buffer(mfs, mfs->bucket_size * initialBucketSize);
    status = mfs->ops.write(__BUCKET_SECTOR(bucket), buffer, mfs->bucket_size * initialBucketSize, mfs->ops.op_context);
    free(buffer);
    if (status) {
        VLOG_ERROR("mfs", "__initiate_directory_record: failed to write directory bucket\n");
        return status;
    }

    record->bucket = bucket;
    record->bucket_length = initialBucketSize;
    return 0;
}

/**
 * @brief Adds a new run of zeroed buckets to the end of a directory chain.
 * @return The first bucket of the new run, or MFS_ENDOFCHAIN if the partition is full.
 */
static uint32_t __expand_directory(struct mfs* mfs, uint32_t lastBucket)
{
    uint32_t initialBucketSize = 0;
    uint32_t bucket;
    uint8_t* buffer;
    int      status;

    bucket = mfs_bucket_map_allocate(mfs->map, MFS_EXPANDSIZE, &initialBucketSize);
    if (bucket == MFS_ENDOFCHAIN) {
        VLOG_ERROR("mfs", "__expand_directory: failed to allocate %u buckets for directory\n", MFS_EXPANDSIZE);
        return MFS_ENDOFCHAIN;
    }

    mfs_bucket_map_set_bucket_link(mfs->map, lastBucket, bucket);

    // Wipe the new bucket to zeros
    buffer = __new_buffer(mfs, mfs->bucket_size * initialBucketSize);
    status = mfs->ops.write(__BUCKET_SECTOR(bucket), buffer, mfs->bucket_size * initialBucketSize, mfs->ops.op_context);
    free(buffer);
    if (status) {
        VLOG_FATAL("mfs", "__expand_directory: failed to expand directory bucket\n");
    }
    return bucket;
}

static void __update_record(struct mfs* mfs, struct mfs_record* record)
{
    VLOG_DEBUG("mfs", "__update_record(record=%s)\n", record->name);
    VLOG_DEBUG("mfs", "__update_record reading sector %llu, length %u\n",
        __BUCKET_SECTOR(record->directory_bucket),
        mfs->bucket_size * record->directory_length
    );
    uint8_t* buffer = __read_sector(mfs, __BUCKET_SECTOR(record->directory_bucket), mfs->bucket_size * record->directory_length);
    uint32_t offset = record->directory_index * (uint32_t)MFS_RECORDSIZE;
    VLOG_DEBUG("mfs", "__update_record: record offset at %u\n", offset);
    __write_record(buffer, offset, record);
    if (mfs->ops.write(__BUCKET_SECTOR(record->directory_bucket), buffer, mfs->bucket_size * record->directory_length, mfs->ops.op_context)) {
        VLOG_FATAL("mfs", "__update_record: failed to update record bucket\n");
    }
    free(buffer);
}

/**
 * @brief Creates a record named <recordName> in the first unused record of the
 *        directory, and expands the directory when all records are in use.
 *        The returned record holds its own copy of <recordName>.
 */
static struct mfs_record* __create_record(struct mfs* mfs, uint32_t directoryBucket, const char* recordName, enum mfs_record_flags flags)
{
    uint32_t bucketLength = 0;
    uint32_t currentBucket = directoryBucket;
    int      status;
    VLOG_DEBUG("mfs", "__create_record(%u, %s)\n", directoryBucket, recordName);

    for (;;) {
        VLOG_DEBUG("mfs", "__create_record: retrieving link and length of bucket %u\n", currentBucket);
        uint32_t bucketLink = mfs_bucket_map_bucket_info(mfs->map, currentBucket, &bucketLength);
        VLOG_DEBUG("mfs", "__create_record: reading sector %llu, count %u\n", __BUCKET_SECTOR(currentBucket), mfs->bucket_size * bucketLength);
        uint8_t* bucketBuffer = __read_sector(mfs, __BUCKET_SECTOR(currentBucket), mfs->bucket_size * bucketLength);

        uint32_t bytesToIterate = mfs->bucket_size * bucketLength * mfs->bytes_per_sector;
        for (uint32_t i = 0; i < bytesToIterate; i += MFS_RECORDSIZE) {
            struct mfs_record* record;
            VLOG_DEBUG("mfs", "__create_record: parsing record %u\n", i);

            record = __parse_record(bucketBuffer, i, currentBucket, bucketLength);
            if (__is_record_used(record)) {
                __delete_record(record);
                continue;
            }
            free(bucketBuffer);

            // Replace the name parsed from the unused record with a copy of the
            // new name. The caller may release <recordName> before the record
            // is written again.
            VLOG_DEBUG("mfs", "__create_record: record %u was available\n", i);
            free((void*)record->name);
            record->name = platform_strdup(recordName);
            if (record->name == NULL) {
                VLOG_ERROR("mfs", "__create_record: failed to copy name %s\n", recordName);
                free(record);
                return NULL;
            }
            record->flags = flags | MFS_RECORD_FLAG_INUSE;
            record->bucket = MFS_ENDOFCHAIN;
            record->bucket_length = 0;
            record->allocated_size = 0;
            record->size = 0;
            if (flags & MFS_RECORD_FLAG_DIRECTORY) {
                status = __initiate_directory_record(mfs, record);
                if (status) {
                    VLOG_ERROR("mfs", "__create_record: failed to initiate directory %s\n", recordName);
                    __delete_record(record);
                    return NULL;
                }
            }
            __update_record(mfs, record);
            return record;
        }
        free(bucketBuffer);

        if (bucketLink == MFS_ENDOFCHAIN) {
            currentBucket = __expand_directory(mfs, currentBucket);
            if (currentBucket == MFS_ENDOFCHAIN) {
                VLOG_ERROR("mfs", "__create_record: failed to expand directory for %s\n", recordName);
                return NULL;
            }
        } else {
            currentBucket = bucketLink;
        }
    }
    return NULL;
}

static struct mfs_record* __create_path(struct mfs* mfs, uint32_t directoryBucket, const char* path, enum mfs_record_flags fileFlags)
{
    char*    safePath = __safe_path(path);
    char**   tokens;
    uint32_t startBucket;
    VLOG_DEBUG("mfs", "__create_path(%u, %s)\n", directoryBucket, path);

    if (safePath == NULL) {
        VLOG_ERROR("mfs", "__create_path: failed to normalize path %s\n", path);
        return NULL;
    }

    // split path into tokens
    tokens = strsplit(safePath, '/');
    if (tokens == NULL) {
        VLOG_ERROR("mfs", "__create_path: failed to split path %s\n", safePath);
        free(safePath);
        return NULL;
    }

    startBucket = directoryBucket;
    for (int i = 0; tokens[i] != NULL; i++) {
        const char*        token = tokens[i];
        int                isLast = tokens[i+1] == NULL;
        uint32_t           flags = isLast ? fileFlags : MFS_RECORD_FLAG_DIRECTORY;
        struct mfs_record* record;

        // skip empty tokens
        if (strlen(token) == 0) {
            continue;
        }

        // the name field must also hold the zero terminator
        if (strlen(token) >= MFS_RECORD_NAME_SIZE) {
            VLOG_ERROR("mfs", "__create_path: name %s in path %s is longer than %d bytes\n",
                token, safePath, MFS_RECORD_NAME_SIZE - 1);
            break;
        }

        // find the token in the bucket
        record = __find_record(mfs, startBucket, token);
        if (record == NULL) {
            record = __create_record(mfs, startBucket, token, flags);
            if (record == NULL) {
                VLOG_ERROR("mfs", "__create_path: failed to create record %s in path %s\n", token, safePath);
                break;
            }
        } else if (strcmp(record->name, token) != 0) {
            // The driver cannot tell the two names apart, so they share one record.
            VLOG_WARNING("mfs", "__create_path: %s in path %s uses the existing record %s, names differ only in case\n",
                token, safePath, record->name);
        }

        // make sure record is a directory, should be if we just
        // created it tho
        if (!isLast && !(record->flags & MFS_RECORD_FLAG_DIRECTORY)) {
            VLOG_ERROR("mfs", "__create_path: record %s in path %s is not a directory\n", token, safePath);
            __delete_record(record);
            break;
        }

        // successful termination condition
        if (isLast) {
            strsplit_free(tokens);
            free(safePath);
            return record;
        }

        startBucket = record->bucket;
        __delete_record(record);
    }
    strsplit_free(tokens);
    free(safePath);
    return NULL;
}

static struct mfs_record* __create_root_record(void)
{
    struct mfs_record* record;

    record = calloc(1, sizeof(struct mfs_record));
    if (record == NULL) {
        return NULL;
    }

    record->name = platform_strdup("<root>");
    record->flags = MFS_RECORD_FLAG_DIRECTORY | MFS_RECORD_FLAG_SYSTEM;
    return record;
}

static struct mfs_record* __find_path(struct mfs* mfs, uint32_t directoryBucket, const char* path)
{
    struct mfs_record* record = NULL;
    char*              safePath = __safe_path(path);
    uint32_t           startBucket;
    char**             tokens;
    VLOG_DEBUG("mfs", "__find_path(%u, %s)\n", directoryBucket, path);

    // If the root path was specified (/ or empty), then we must fake the root
    // record for MFS
    if (safePath == NULL || strlen(safePath) == 0) {
        free(safePath);
        return __create_root_record();
    }

    // split path into tokens
    tokens = strsplit(safePath, '/');
    if (tokens == NULL) {
        VLOG_ERROR("mfs", "__find_path: failed to split path %s\n", safePath);
        free(safePath);
        return NULL;
    }

    startBucket = directoryBucket;
    for (int i = 0; tokens[i] != NULL; i++) {
        const char* token = tokens[i];

        // skip empty tokens
        if (strlen(token) == 0) {
            continue;
        }

        // cleanup any previous record
        if (record != NULL) {
            __delete_record(record);
        }

        // find the token in the bucket
        record = __find_record(mfs, startBucket, token);
        if (record == NULL) {
            break;
        }

        // make sure record is a directory, should be if we just
        // created it tho
        if (!(record->flags & MFS_RECORD_FLAG_DIRECTORY)) {
            VLOG_ERROR("mfs", "__find_path: record %s in path %s is not a directory\n", token, safePath);
            __delete_record(record);
            record = NULL;
            break;
        }

        startBucket = record->bucket;
    }
    strsplit_free(tokens);
    free(safePath);
    return record;
}

static int __write_file_data(struct mfs* mfs, struct mfs_record* record, const uint8_t* data, size_t length)
{
    int status;

    status = __ensure_bucket_space(mfs, record, length);
    if (status) {
        VLOG_ERROR("mfs", "__write_file_data: failed to allocate space for %s\n", record->name);
        return status;
    }

    status = __fill_bucket_chain(mfs, record->bucket, record->bucket_length, data, length);
    if (status) {
        VLOG_ERROR("mfs", "__write_file_data: failed to write data of %s\n", record->name);
        return status;
    }

    // Update the record
    record->size = (uint64_t)length;
    __update_record(mfs, record);
    return 0;
}

int mfs_create_file(struct mfs* mfs, const char* path, enum mfs_record_flags flags, uint8_t* data, size_t length)
{
    struct mfs_record* record;
    int                status = 0;
    int                masterStatus;

    // Locate the record
    record = __find_path(mfs, mfs->root_bucket, path);
    if (record == NULL) {
        VLOG_DEBUG("mfs", "mfs_create_file: /%s is a new %s\n", path, ((flags & MFS_RECORD_FLAG_DIRECTORY) ? "directory" : "file"));
        record = __create_path(mfs, mfs->root_bucket, path, flags);
        if (record == NULL) {
            VLOG_ERROR("mfs", "mfs_create_file: failed to create /%s\n", path);
            status = -1;
        }
    }

    if (record != NULL && data != NULL) {
        status = __write_file_data(mfs, record, data, length);
    }
    __delete_record(record);

    // Creating the path and writing the data allocate buckets, also when a
    // later step failed. Move the free bucket of the master record past them,
    // or the next allocation on the partition hands out buckets in use.
    masterStatus = mfs_update_master_record(mfs);
    if (masterStatus) {
        VLOG_ERROR("mfs", "mfs_create_file: failed to update the master record after /%s\n", path);
        if (status == 0) {
            status = masterStatus;
        }
    }
    return status;
}

int mfs_create_directory(struct mfs* mfs, const char* path)
{
    return mfs_create_file(mfs, path, MFS_RECORD_FLAG_DIRECTORY, NULL, 0);
}
