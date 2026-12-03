#include "consumer/grpc_service.hpp"
#include "consumer/partial_upload.hpp"
#include "common/util.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
namespace fs = std::filesystem;
namespace proto = mediaupload::v1;
namespace media {
namespace {
struct UploadPermit {
  ConsumerApp& app;
  bool held = false;
  explicit UploadPermit(ConsumerApp& a) : app(a), held(a.upload_slots_.try_acquire()) {
    if (held) app.metrics_.active_uploads.fetch_add(1);
  }
  ~UploadPermit() {
    if (held) { app.metrics_.active_uploads.fetch_sub(1); app.upload_slots_.release(); }
  }
};
struct UploadIdGuard {
  std::mutex& mutex;
  std::unordered_set<std::string>& active;
  const std::string& id;
  bool held;
  UploadIdGuard(std::mutex& mutex, std::unordered_set<std::string>& active, const std::string& id)
    : mutex(mutex), active(active), id(id) {
    std::lock_guard lock(mutex);
    held = active.insert(id).second;
  }
  ~UploadIdGuard() {
    if (held) { std::lock_guard lock(mutex); active.erase(id); }
  }
  UploadIdGuard(const UploadIdGuard&) = delete;
  UploadIdGuard& operator=(const UploadIdGuard&) = delete;
};
}
grpc::Status UploadService::UploadVideo(grpc::ServerContext* ctx,
    grpc::ServerReader<proto::UploadRequest>* reader, proto::UploadReply* reply) {
  UploadPermit permit(app_);
  if (!permit.held) {
    reply->set_result(proto::SERVER_BUSY); reply->set_message("Maximum concurrent incoming uploads reached");
    return grpc::Status::OK;
  }
  const auto reject = [&](proto::UploadResult result, const std::string& reason) {
    reply->set_result(result); reply->set_message(reason);
    return grpc::Status::OK;
  };
  proto::UploadRequest request;
  if (!reader->Read(&request) || !request.has_metadata())
    return reject(proto::INVALID_FILE, "First message must be metadata");
  const proto::UploadMetadata header = request.metadata();
  reply->set_upload_id(header.upload_id());
  if (!valid_token(header.upload_id()) || !valid_token(header.producer_id()) ||
      header.original_filename().empty() || header.original_filename().size() > 1024 ||
      header.total_size_bytes() == 0 || header.total_size_bytes() > app_.config_.max_file_bytes)
    return reject(proto::INVALID_FILE, "Invalid metadata, zero size, or exceeds maximum allowed upload");
  UploadIdGuard upload(uploads_mutex_, active_upload_ids_, header.upload_id());
  if (!upload.held) return reject(proto::SERVER_BUSY, "Upload ID is already in use");
  PartialUpload partial(app_.incoming(), header.upload_id());
  const auto ttl = std::chrono::hours(app_.config_.partial_ttl_hours);
  try {
    const auto offset = header.resume_offset();
    auto saved = partial.load(ttl);
    Sha256 hash;
    PartialMetadata meta{header.producer_id(), header.original_filename(), header.total_size_bytes(),
      std::chrono::system_clock::to_time_t(std::chrono::system_clock::now())};
    if (offset > 0) {
      if (!saved || offset != saved->received || meta.producer_id != saved->producer_id ||
          meta.filename != saved->filename || meta.total_size != saved->total_size) {
        log_line("receiver", "rejected resume upload=" + header.upload_id() + " offset=" + std::to_string(offset));
        return reject(proto::INVALID_FILE, "Resume offset or metadata does not match partial upload");
      }
      meta = *saved;
      std::ifstream input(partial.path(), std::ios::binary);
      hash.read_prefix(input, offset);
    } else {
      if (saved && saved->received > 0)
        log_line("receiver", "discarding partial upload=" + header.upload_id() + " for offset=0 restart");
      std::ofstream output(partial.path(), std::ios::binary | std::ios::trunc);
      output.close();
      if (!output) throw std::runtime_error("Cannot create temporary file");
      partial.checkpoint(meta);
    }
    {
      std::ofstream output(partial.path(), std::ios::binary | std::ios::app);
      if (!output) throw std::runtime_error("Cannot append to temporary file");
      while (reader->Read(&request)) {
        if (ctx->IsCancelled()) break;
        if (!request.has_chunk()) throw std::invalid_argument("Unexpected metadata or missing chunk");
        const auto& chunk = request.chunk();
        if (chunk.empty() || chunk.size() > 256 * 1024 ||
            chunk.size() > meta.total_size - meta.received)
          throw std::invalid_argument("Chunk invalid or declared file size exceeded");
        output.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        output.flush();
        if (!output) throw std::runtime_error("Temporary file write or flush failed");
        hash.update(chunk);
        meta.received += chunk.size();
        partial.checkpoint(meta);
      }
    }
    if (ctx->IsCancelled() || meta.received != meta.total_size) {
      log_line("receiver", "kept partial upload=" + header.upload_id() +
        " received_bytes=" + std::to_string(meta.received));
      if (ctx->IsCancelled()) return grpc::Status(grpc::StatusCode::CANCELLED, "Upload interrupted");
      return reject(proto::INVALID_FILE, "Received bytes do not match declared size");
    }
    const std::string sha = hash.finish();
    // Serialize all admissions: idempotency, duplicate checks, queue slot check,
    // DB insert, and publication of the descriptor to the queue.
    std::lock_guard admission(app_.admission_mutex_);
    if (auto previous = app_.database_.by_upload_id(header.upload_id())) {
      reply->set_result(proto::ALREADY_ACCEPTED);
      reply->set_video_id(previous->id);
      reply->set_message("Upload id already recorded, state=" + previous->state);
    } else if (auto match = app_.database_.by_hash(sha)) {
      reply->set_result(proto::DUPLICATE); reply->set_video_id(match->id);
      reply->set_message("Byte-identical content already accepted (SHA-256)");
      app_.metrics_.duplicates.fetch_add(1);
    } else if (!app_.queue_.has_room()) {
      reply->set_result(proto::QUEUE_FULL); reply->set_message("Waiting queue is full; incoming video dropped");
      app_.metrics_.dropped.fetch_add(1);
    } else {
      Video v;
      v.id = random_hex(); v.upload_id = header.upload_id(); v.producer_id = header.producer_id();
      v.original_filename = safe_filename(header.original_filename()); v.sha256 = sha;
      v.original_size = meta.received; v.temp_name = v.id + ".part"; v.state = "QUEUED";
      if (!app_.database_.insert_queued(v)) {
        reply->set_result(proto::DUPLICATE);
        reply->set_message("Concurrent uniqueness conflict; retry or check status");
        app_.metrics_.duplicates.fetch_add(1);
      } else {
        const auto worker_path = app_.incoming() / v.temp_name;
        try { fs::rename(partial.path(), worker_path); }
        catch (const fs::filesystem_error&) {
          app_.database_.remove_queued(v.id);
          throw;
        }
        if (!app_.queue_.try_push(v)) {
          // Only workers can change queue depth under the admission mutex.
          app_.database_.mark_failed(v.id, "Service shut down during queue insertion");
          fs::remove(worker_path);
          reply->set_result(proto::SERVER_ERROR);
          reply->set_message("Service shutting down");
        } else {
          reply->set_result(proto::QUEUED); reply->set_video_id(v.id);
          reply->set_message("Upload accepted for background processing");
          app_.metrics_.accepted.fetch_add(1);
          log_line("admission", "QUEUED video=" + v.id + " producer=" + v.producer_id +
            " queue_depth=" + std::to_string(app_.queue_.size()));
        }
      }
    }
    reply->set_queue_depth(static_cast<std::uint32_t>(app_.queue_.size()));
    try { partial.discard(); }
    catch (const std::exception& error) {
      log_line("receiver", "cannot clean upload=" + header.upload_id() + " error=" + error.what());
    }
    return grpc::Status::OK;
  } catch (const std::invalid_argument& error) {
    try { partial.discard(); }
    catch (const std::exception& cleanup) {
      log_line("receiver", "cannot clean upload=" + header.upload_id() + " error=" + cleanup.what());
    }
    log_line("receiver", "rejected upload=" + header.upload_id() + " error=" + error.what());
    return reject(proto::INVALID_FILE, error.what());
  } catch (const std::exception& error) {
    try { partial.load(ttl); }
    catch (const std::exception& cleanup) {
      log_line("receiver", "cannot check upload=" + header.upload_id() + " error=" + cleanup.what());
    }
    log_line("receiver", "error upload=" + header.upload_id() + " error=" + error.what());
    return reject(proto::SERVER_ERROR, error.what());
  }
}
grpc::Status UploadService::GetUploadStatus(grpc::ServerContext*,
    const proto::StatusRequest* req, proto::StatusReply* reply) {
  if (!valid_token(req->upload_id())) return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "Invalid upload ID");
  try {
    UploadIdGuard upload(uploads_mutex_, active_upload_ids_, req->upload_id());
    if (!upload.held) return grpc::Status(grpc::StatusCode::UNAVAILABLE, "Upload ID is active");
    if (const auto accepted = app_.database_.by_upload_id(req->upload_id())) {
      reply->set_found(true); reply->set_video_id(accepted->id);
      reply->set_state(accepted->state); reply->set_message(accepted->error);
    } else if (req->include_partial()) {
      PartialUpload partial(app_.incoming(), req->upload_id());
      if (const auto meta = partial.load(std::chrono::hours(app_.config_.partial_ttl_hours))) {
        std::ifstream input(partial.path(), std::ios::binary);
        Sha256 hash;
        hash.read_prefix(input, meta->received);
        reply->set_found(true); reply->set_state("PARTIAL");
        reply->set_received_bytes(meta->received); reply->set_partial_sha256(hash.finish());
      }
    }
    return grpc::Status::OK;
  } catch (const std::exception& e) { return grpc::Status(grpc::StatusCode::INTERNAL, e.what()); }
}
grpc::Status UploadService::Health(grpc::ServerContext*,
    const proto::HealthRequest*, proto::HealthReply* reply) {
  reply->set_healthy(true); reply->set_service("media-upload-consumer");
  return grpc::Status::OK;
}
}
