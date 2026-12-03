#pragma once
#include "media.grpc.pb.h"
#include <cstddef>
#include <filesystem>
#include <string>

namespace media {
struct UploadOptions {
  std::size_t chunk_bytes = 64 * 1024;
  int deadline_seconds = 1800;
  int retries = 0;
};

struct UploadOutcome {
  grpc::Status transport;
  mediaupload::v1::UploadReply reply;
};

void producer_log(const std::string& worker, const std::string& message);
bool video_extension(const std::filesystem::path& path);
UploadOutcome upload_file(const UploadOptions& options, mediaupload::v1::MediaUploadService::Stub& client,
                          const std::string& producer_id, const std::filesystem::path& path);
}
