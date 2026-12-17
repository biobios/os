#pragma once
#include "VFS.hpp"
#include "BlockDevice.hpp"
#include <cstdint>
#include <memory>

#include "BufferCache.hpp"

namespace oz {

#pragma pack(push, 1)
struct FAT32_BPB {
    std::uint8_t  jmp[3];
    char          oem[8];
    std::uint16_t bytes_per_sector;
    std::uint8_t  sectors_per_cluster;
    std::uint16_t reserved_sectors;
    std::uint8_t  fat_count;
    std::uint16_t root_dir_entries;
    std::uint16_t total_sectors_16;
    std::uint8_t  media_descriptor;
    std::uint16_t sectors_per_fat_16;
    std::uint16_t sectors_per_track;
    std::uint16_t head_count;
    std::uint32_t hidden_sectors;
    std::uint32_t total_sectors_32;
    
    // FAT32 Extended Boot Record
    std::uint32_t sectors_per_fat_32;
    std::uint16_t flags;
    std::uint16_t fat_version;
    std::uint32_t root_cluster;
    std::uint16_t fsinfo_sector;
    std::uint16_t backup_boot_sector;
    std::uint8_t  reserved[12];
    std::uint8_t  drive_number;
    std::uint8_t  nt_flags;
    std::uint8_t  signature;
    std::uint32_t volume_id;
    char          volume_label[11];
    char          sys_identifier[8];
};

struct FAT_DirEntry {
    char          name[11];
    std::uint8_t  attr;
    std::uint8_t  nt_reserved;
    std::uint8_t  creation_time_tenth;
    std::uint16_t creation_time;
    std::uint16_t creation_date;
    std::uint16_t last_access_date;
    std::uint16_t cluster_high;
    std::uint16_t write_time;
    std::uint16_t write_date;
    std::uint16_t cluster_low;
    std::uint32_t size;
};
#pragma pack(pop)

class FAT32FileSystem;

class FAT32File : public File {
private:
    FAT32FileSystem* fs;
    std::uint32_t first_cluster;
    std::size_t size;
    std::size_t current_offset;

    // Meta data for write-back
    std::uint32_t dir_cluster;
    std::uint32_t dir_entry_offset;
    bool is_dirty;

    void flushMetadata();

public:
    FAT32File(FAT32FileSystem* fs, std::uint32_t first_cluster, std::size_t size, std::uint32_t dir_cluster = 0, std::uint32_t dir_entry_offset = 0);
    ~FAT32File() override;

    std::size_t read(void* buffer, std::size_t count) override;
    std::size_t write(const void* buffer, std::size_t count) override;
    bool seek(std::size_t offset) override;
    std::size_t getSize() const override;
    void close() override;
};

class FAT32Directory : public Directory {
private:
    FAT32FileSystem* fs;
    std::uint32_t first_cluster;
    std::uint32_t current_cluster;
    std::uint32_t offset_in_cluster;

public:
    FAT32Directory(FAT32FileSystem* fs, std::uint32_t first_cluster);
    ~FAT32Directory() override = default;

    bool readEntry(char* nameOut, std::size_t maxLen, bool& isDirOut) override;
    void close() override;
    std::uint32_t getFirstCluster() const { return first_cluster; }
};

class FAT32FileSystem : public FileSystem {
private:
    BlockDevice* block_device;
    BufferCacheManager* cache;
    FAT32_BPB bpb;
    
    std::uint32_t fat_start_sector;
    std::uint32_t data_start_sector;
    
public:
    FAT32FileSystem(BlockDevice* device, BufferCacheManager* cache);
    ~FAT32FileSystem() override = default;

    bool init();

    std::unique_ptr<File> openFile(const char* path) override;
    std::unique_ptr<Directory> openDir(const char* path) override;

    // Capability-based relative open operations
    std::uint32_t getRootCluster() const { return bpb.root_cluster; }
    std::unique_ptr<File> openFileAt(std::uint32_t base_cluster, const char* rel_path) override;
    std::unique_ptr<Directory> openDirAt(std::uint32_t base_cluster, const char* rel_path) override;



    // Helper functions for reading clusters
    std::uint32_t getNextCluster(std::uint32_t current_cluster);
    bool readCluster(std::uint32_t cluster, void* buffer);
    std::uint32_t getClusterSize() const;
    
    // Helper functions for writing clusters
    bool writeCluster(std::uint32_t cluster, const void* buffer);
    std::uint32_t allocateCluster();
    bool setNextCluster(std::uint32_t cluster, std::uint32_t next_cluster);
    bool updateDirEntrySize(std::uint32_t dir_cluster, std::uint32_t offset, std::uint32_t new_size);

private:
    std::uint32_t findEntryInDir(std::uint32_t dir_cluster, const char* name, FAT_DirEntry& out_entry, std::uint32_t& out_dir_cluster, std::uint32_t& out_entry_offset);
    void formatShortName(const char* name, char* out_name11);
};

} // namespace oz
