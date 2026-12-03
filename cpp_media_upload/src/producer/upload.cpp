#include "producer/upload.hpp"
#include "common/util.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <syncstream>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace proto = mediaupload::v1;
namespace media {
void producer_log(const std::string& worker, const std::string& message) {
  std::osyncstream(std::cout) << media::utc_now() << " [" << worker << "] " << message << std::endl;
}
bool video_extension(const fs::path& file) {
  std::string ext = file.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
  return ext == ".mp4" || ext == ".mkv" || ext == ".mov" || ext == ".webm";
}
static grpc::Status upload_attempt(const UploadOptions& cfg, proto::MediaUploadService::Stub& client,
                            const proto::UploadMetadata& metadata, std::istream& input,
                            proto::UploadReply& result) {
  const auto& name = metadata.original_filename();
  const auto& producer_id = metadata.producer_id();
  const auto offset = metadata.resume_offset();
  const auto bytes = metadata.total_size_bytes();
  if (offset > 0)
    producer_log(producer_id, "resuming file=" + name + " from_byte=" + std::to_string(offset) +
      " of " + std::to_string(bytes));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(cfg.deadline_seconds));
  auto stream = client.UploadVideo(&context, &result);
  proto::UploadRequest header;
  *header.mutable_metadata() = metadata;
  bool wrote = stream->Write(header);
  std::vector<char> buffer(cfg.chunk_bytes);
  std::uint64_t sent = 0;
  while (wrote && offset + sent < bytes) {
    const auto remaining = bytes - offset - sent;
    input.read(buffer.data(), static_cast<std::streamsize>(std::min<std::uint64_t>(buffer.size(), remaining)));
    const auto count = input.gcount();
    if (!input) { context.TryCancel(); break; }
    proto::UploadRequest packet;
    packet.set_chunk(buffer.data(), static_cast<std::size_t>(count));
    wrote = stream->Write(packet);
    if (wrote) sent += static_cast<std::uint64_t>(count);
  }
  stream->WritesDone();
  const auto grpc_status = stream->Finish();
  const std::string attempt = "file=" + name + " bytes_sent=" + std::to_string(sent);
  const std::string resumed = offset > 0 ? " resumed=true" : " resumed=false";
  if (!grpc_status.ok()) {
    producer_log(producer_id, "gRPC FAILED " + attempt + " status=" + grpc_status.error_message() + resumed);
  } else {
    producer_log(producer_id, "upload " + attempt +
      " result=" + proto::UploadResult_Name(result.result()) +
      " video=" + result.video_id() + " queue_depth=" + std::to_string(result.queue_depth()) +
      " message=" + result.message() + resumed);
  }
  return grpc_status;
}

UploadOutcome upload_file(const UploadOptions& cfg, proto::MediaUploadService::Stub& client,
                const std::string& producer_id, const fs::path& path) {
  const auto bytes = fs::file_size(path);
  if (bytes == 0) { producer_log(producer_id, "skipping empty file " + path.string()); return {}; }
  const auto mtime = fs::last_write_time(path);
  const auto name = path.filename().string();
  std::string upload_id = media::source_upload_id(producer_id, path, bytes, mtime);
  std::optional<std::uint64_t> rejected_offset;
  grpc::Status last_error;
  for (int attempt = 0; attempt <= cfg.retries; ++attempt) {
    if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(250 * attempt));
    if (fs::file_size(path) != bytes || fs::last_write_time(path) != mtime)
      throw std::runtime_error("Source file changed during upload: " + path.string());

    proto::StatusReply status;
    for (;;) {
      grpc::ClientContext context;
      context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
      proto::StatusRequest request; request.set_upload_id(upload_id); request.set_include_partial(true);
      const auto rpc = client.GetUploadStatus(&context, request, &status);
      if (!rpc.ok()) {
        last_error = rpc;
        producer_log(producer_id, "gRPC FAILED file=" + name + " resumed=false bytes_sent=0 status=" + rpc.error_message());
        break;
      }
      if (!status.found() || status.state() == "PARTIAL") {
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("Cannot read source file: " + path.string());
        std::uint64_t offset = 0;
        if (status.state() == "PARTIAL") {
          const auto received = status.received_bytes();
          bool prefix_matches = false;
          if (received <= bytes) {
            media::Sha256 hash;
            hash.read_prefix(input, received);
            prefix_matches = hash.finish() == status.partial_sha256();
          }
          if (!prefix_matches)
            producer_log(producer_id, "partial prefix mismatch file=" + name + " restarting from byte 0");
          else if (received == rejected_offset)
            producer_log(producer_id, "resume rejected file=" + name + " restarting from byte 0");
          else
            offset = received;
        }
        input.seekg(static_cast<std::streamoff>(offset));
        if (!input) throw std::runtime_error("Cannot seek source file: " + path.string());
        proto::UploadMetadata meta;
        meta.set_upload_id(upload_id); meta.set_producer_id(producer_id);
        meta.set_original_filename(name); meta.set_total_size_bytes(bytes); meta.set_resume_offset(offset);
        proto::UploadReply reply;
        last_error = upload_attempt(cfg, client, meta, input, reply);
        if (!last_error.ok()) break;
        if (offset > 0 && reply.result() == proto::INVALID_FILE && !rejected_offset) {
          // Recheck after a rejection. Another receiver may have advanced the prefix.
          rejected_offset = offset;
          continue;
        }
        return {grpc::Status::OK, std::move(reply)};
      }
      if (status.state() != "FAILED") {
        producer_log(producer_id, "already recorded " + name + " state=" + status.state() +
          " video=" + status.video_id() + " resumed=false bytes_sent=0");
        proto::UploadReply reply;
        reply.set_result(proto::ALREADY_ACCEPTED);
        reply.set_video_id(status.video_id());
        reply.set_message("Upload already recorded, state=" + status.state());
        return {grpc::Status::OK, std::move(reply)};
      }
      // Keep failed records and use a repeatable successor so that its stream can also resume.
      upload_id = media::sha256_hex(upload_id + "|retry|" + status.video_id());
      rejected_offset.reset();
    }
  }
  return {last_error, {}};
}
}
