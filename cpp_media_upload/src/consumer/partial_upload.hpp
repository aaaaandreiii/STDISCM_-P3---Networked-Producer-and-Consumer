#pragma once
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace media {
struct PartialMetadata {
  std::string producer_id, filename;
  std::uint64_t total_size;
  std::int64_t created_at;
  std::uint64_t received = 0;
};

class PartialUpload {
 public:
  PartialUpload(const std::filesystem::path& incoming, const std::string& upload_id);
  const std::filesystem::path& path() const { return path_; }
  std::optional<PartialMetadata> load(std::chrono::hours ttl);
  void checkpoint(const PartialMetadata& metadata);
  void discard();
  void clear_metadata();
 private:
  std::filesystem::path path_, metadata_path_, staging_path_;
};
}
