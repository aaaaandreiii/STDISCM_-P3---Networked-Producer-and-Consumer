#include "consumer/partial_upload.hpp"
#include "consumer/app.hpp"
#include "common/util.hpp"
#include <fstream>
#include <iomanip>
#include <stdexcept>

namespace fs = std::filesystem;
namespace media {
PartialUpload::PartialUpload(const fs::path& incoming, const std::string& upload_id)
  : path_(incoming / (upload_id + ".partial")), metadata_path_(path_.string() + ".meta"),
    staging_path_(metadata_path_.string() + ".tmp") {}

std::optional<PartialMetadata> PartialUpload::load(std::chrono::hours ttl) {
  fs::remove(staging_path_);
  const auto data_status = fs::symlink_status(path_);
  const auto meta_status = fs::symlink_status(metadata_path_);
  if (!fs::exists(data_status) && !fs::exists(meta_status)) return std::nullopt;

  if (fs::is_regular_file(data_status) && fs::is_regular_file(meta_status) &&
      fs::file_size(metadata_path_) <= 4096) {
    std::ifstream input(metadata_path_, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot open partial upload metadata");
    PartialMetadata meta{};
    if (input >> std::quoted(meta.producer_id) >> std::quoted(meta.filename) >> meta.total_size
              >> meta.created_at >> meta.received) {
      const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
      const auto size = fs::file_size(path_);
      if ((input >> std::ws).eof() && valid_token(meta.producer_id) &&
          !meta.filename.empty() && meta.filename.size() <= 1024 && meta.total_size > 0 &&
          meta.received <= meta.total_size && meta.received <= size && meta.created_at > 0 &&
          meta.created_at <= now && now - meta.created_at < std::chrono::seconds(ttl).count()) {
        if (size > meta.received) {
          fs::resize_file(path_, meta.received);
          log_line("receiver", "trimmed uncommitted bytes file=" + path_.filename().string());
        }
        return meta;
      }
    }
  }
  discard();
  log_line("receiver", "discarded invalid or expired partial file=" + path_.filename().string());
  return std::nullopt;
}

void PartialUpload::checkpoint(const PartialMetadata& meta) {
  // The previous checkpoint survives a process crash anywhere before rename.
  // Bytes beyond that checkpoint can be truncated before the next read or append.
  fs::remove(staging_path_);
  std::ofstream output(staging_path_, std::ios::binary | std::ios::trunc);
  output << std::quoted(meta.producer_id) << ' ' << std::quoted(meta.filename) << ' '
         << meta.total_size << ' ' << meta.created_at << ' ' << meta.received << '\n';
  output.close();
  if (!output) throw std::runtime_error("Cannot checkpoint partial upload");
  fs::rename(staging_path_, metadata_path_);
}

void PartialUpload::clear_metadata() {
  fs::remove(metadata_path_);
  fs::remove(staging_path_);
}

void PartialUpload::discard() {
  fs::remove(path_);
  clear_metadata();
}
}
