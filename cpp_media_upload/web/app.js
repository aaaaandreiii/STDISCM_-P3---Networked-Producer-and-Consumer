'use strict';
const gallery = document.getElementById('gallery');
const search = document.getElementById('search');
const modal = document.getElementById('player-modal');
const fullPlayer = document.getElementById('full-player');
const modalTitle = document.getElementById('modal-title');
const modalCaption = document.getElementById('modal-caption');
const uploadButton = document.getElementById('upload-button');
const fileInput = document.getElementById('upload-file');
const uploadFeedback = document.getElementById('upload-feedback');
const uploadStatus = document.getElementById('upload-status');
const uploadProgress = document.getElementById('upload-progress');
let videos = [];
let lastSignature = '';
let selectedFilter = '';
let pendingUpload = '';

function formatBytes(n) {
  if (!n) return '0 B';
  const unit = Math.min(Math.floor(Math.log(n) / Math.log(1024)), 3);
  return `${(n / (1024 ** unit)).toFixed(unit === 0 ? 0 : 1)} ${['B','KiB','MiB','GiB'][unit]}`;
}
function openPlayer(item) {
  stopPreviews();
  modalTitle.textContent = item.filename;
  modalCaption.textContent = `${item.producer} · ${formatBytes(item.final_bytes)}${item.compressed ? ' · compressed' : ''}`;
  fullPlayer.src = item.stream_url;
  modal.showModal();
  fullPlayer.play().catch(() => {});
}
function stopPreviews() {
  gallery.querySelectorAll('video').forEach(v => {
    v.pause(); v.removeAttribute('src'); v.load(); v.classList.remove('playing');
  });
}
function makeCard(item) {
  const card = document.createElement('button'); card.type = 'button'; card.className = 'video-card';
  card.setAttribute('aria-label', `Watch ${item.filename}`);
  const frame = document.createElement('div'); frame.className = 'media-box';
  const thumb = document.createElement('img'); thumb.src = item.thumbnail_url; thumb.alt = '';
  thumb.loading = 'lazy';
  const preview = document.createElement('video'); preview.muted = true;
  preview.playsInline = true; preview.preload = 'none'; preview.controls = false;
  const playIcon = document.createElement('div'); playIcon.className = 'play-icon'; playIcon.textContent = '▶';
  const note = document.createElement('span'); note.className = 'preview-note'; note.textContent = '10s preview';
  frame.append(thumb, preview, playIcon, note);
  const info = document.createElement('div'); info.className = 'video-info';
  const name = document.createElement('p'); name.className = 'video-name'; name.textContent = item.filename;
  const meta = document.createElement('div'); meta.className = 'video-sub';
  const source = document.createElement('span'); source.textContent = item.producer;
  const size = document.createElement('span'); size.className = 'tag'; size.textContent = formatBytes(item.final_bytes);
  meta.append(source, size); info.append(name, meta); card.append(frame, info);
  let hoverTimer;
  function startPreview() {
    clearTimeout(hoverTimer);
    hoverTimer = setTimeout(() => {
      if (!card.isConnected || modal.open) return;
      preview.src = item.preview_url;
      preview.classList.add('playing');
      preview.play().catch(() => {preview.classList.remove('playing');});
    }, 170);
  }
  function endPreview() {
    clearTimeout(hoverTimer);
    preview.pause(); preview.removeAttribute('src'); preview.load(); preview.classList.remove('playing');
  }
  card.addEventListener('pointerenter', event => {if (event.pointerType !== 'touch') startPreview();});
  card.addEventListener('pointerleave', endPreview);
  card.addEventListener('blur', endPreview);
  preview.addEventListener('ended', endPreview);
  card.addEventListener('click', () => openPlayer(item));
  return card;
}
function paint() {
  stopPreviews(); gallery.replaceChildren();
  const items = videos.filter(v => `${v.filename} ${v.producer}`.toLowerCase().includes(selectedFilter));
  if (!items.length) {
    const empty = document.createElement('div'); empty.className = 'empty';
    empty.textContent = videos.length ? 'No videos match your filter.' : 'No processed videos yet. Run the producer to upload some!';
    gallery.append(empty); return;
  }
  for (const item of items) gallery.append(makeCard(item));
}
async function refresh() {
  try {
    const [videosResponse, statsResponse] = await Promise.all([
      fetch('/api/videos', {cache:'no-store'}), fetch('/api/stats', {cache:'no-store'})
    ]);
    if (!videosResponse.ok || !statsResponse.ok) throw new Error(`HTTP ${videosResponse.status}/${statsResponse.status}`);
    const [data, stats] = await Promise.all([videosResponse.json(), statsResponse.json()]);
    const signature = JSON.stringify(data.map(v => [v.id,v.final_bytes,v.status]));
    videos = data;
    if (signature !== lastSignature) { lastSignature = signature; paint(); }
    document.getElementById('ready-count').textContent = stats.ready_total;
    document.getElementById('queue-count').textContent = `${stats.queue_depth} / ${stats.queue_capacity}`;
    document.getElementById('workers-count').textContent = stats.active_workers;
    document.getElementById('drop-count').textContent = `${stats.dropped_this_run} / ${stats.duplicates_this_run}`;
    document.getElementById('health').textContent = 'Consumer online';
    document.getElementById('live-dot').classList.add('live');
  } catch (error) {
    document.getElementById('health').textContent = 'Consumer unavailable';
    document.getElementById('live-dot').classList.remove('live');
    if (!videos.length) {
      lastSignature = '';
      const empty = document.createElement('div');
      empty.className = 'empty';
      empty.textContent = 'Unable to load videos. Check consumer logs and network access.';
      gallery.replaceChildren(empty);
    }
    console.warn('Dashboard refresh failed', error);
  }
}
function closePlayer() {
  fullPlayer.pause(); fullPlayer.removeAttribute('src'); fullPlayer.load();
  if (modal.open) modal.close();
}
function reportUpload(message, error = false) {
  uploadFeedback.hidden = false;
  uploadStatus.textContent = message;
  uploadFeedback.classList.toggle('error', error);
}
async function checkUpload() {
  const id = pendingUpload;
  if (!id) return;
  try {
    const response = await fetch('/api/videos/' + encodeURIComponent(id), {cache:'no-store'});
    if (!response.ok) return;
    const video = await response.json();
    if (pendingUpload !== id) return;
    if (video.status === 'READY') {
      pendingUpload = '';
      reportUpload(video.filename + ' is ready to play.');
      refresh();
    } else if (video.status === 'FAILED') {
      pendingUpload = '';
      reportUpload(video.filename + ' could not be processed. ' + (video.error || ''), true);
    }
  } catch {
    // Retry with the next dashboard refresh.
  }
}
function sendVideo(url, file) {
  pendingUpload = '';
  uploadButton.disabled = true;
  uploadProgress.hidden = false;
  uploadProgress.value = 0;
  reportUpload('Uploading ' + file.name + '…');
  const xhr = new XMLHttpRequest();
  xhr.open('POST', url);
  xhr.responseType = 'json';
  xhr.timeout = 16 * 60 * 1000;
  xhr.setRequestHeader('Content-Type', 'application/octet-stream');
  xhr.setRequestHeader('X-Filename', encodeURIComponent(file.name));
  xhr.upload.addEventListener('progress', event => {
    if (event.lengthComputable) uploadProgress.value = event.loaded / event.total * 100;
  });
  xhr.upload.addEventListener('load', () => {
    uploadProgress.hidden = true;
    reportUpload('File received by Producer. Waiting for Consumer…');
  });
  xhr.addEventListener('load', () => {
    const result = xhr.response;
    if (result?.result === 'QUEUED' || result?.result === 'ALREADY_ACCEPTED') {
      pendingUpload = result.video_id;
      reportUpload('Video accepted. Waiting for processing…');
      checkUpload();
    } else if (result?.result === 'DUPLICATE') {
      reportUpload('This video is already in the library or is being processed.');
    } else {
      reportUpload(result?.message || 'Upload failed (HTTP ' + xhr.status + ').', true);
    }
  });
  xhr.addEventListener('error', () => reportUpload('Could not reach the Producer. Check the upload connection and try again.', true));
  xhr.addEventListener('timeout', () => reportUpload('The Producer did not respond in time.', true));
  xhr.addEventListener('loadend', () => {
    uploadButton.disabled = false;
    uploadProgress.hidden = true;
  });
  xhr.send(file);
}
async function configureUpload() {
  try {
    const response = await fetch('/api/upload-config', {cache:'no-store'});
    if (!response.ok) return;
    const config = await response.json();
    if (!config.url) return;
    const endpoint = new URL(config.url);
    if (!['http:', 'https:'].includes(endpoint.protocol) || endpoint.username || endpoint.password) return;
    uploadButton.addEventListener('click', () => fileInput.click());
    fileInput.addEventListener('change', () => {
      const file = fileInput.files[0];
      fileInput.value = '';
      if (!file || uploadButton.disabled) return;
      if (!/\.(mp4|mov|mkv|webm)$/i.test(file.name) || file.size === 0) {
        reportUpload('Choose a nonempty MP4, MOV, MKV, or WebM file.', true);
      } else if (file.size > config.max_bytes) {
        reportUpload('Choose a video smaller than ' + formatBytes(config.max_bytes) + '.', true);
      } else {
        sendVideo(endpoint.href, file);
      }
    });
    uploadButton.hidden = false;
  } catch (error) {
    console.warn('Could not load browser upload configuration', error);
  }
}
document.getElementById('refresh').addEventListener('click', refresh);
document.getElementById('close-player').addEventListener('click', closePlayer);
modal.addEventListener('close', () => { fullPlayer.pause(); fullPlayer.removeAttribute('src'); fullPlayer.load(); });
modal.addEventListener('click', event => {if (event.target === modal) closePlayer();});
search.addEventListener('input', event => {selectedFilter = event.target.value.trim().toLowerCase();paint();});
configureUpload();
refresh(); setInterval(() => { refresh(); checkUpload(); }, 4000);
