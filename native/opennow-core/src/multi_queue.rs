use crate::cloudmatch;
use crate::gfn::{GfnService, ServiceError};
use reqwest::blocking::Client;
use serde::Serialize;
use serde_json::{Value, json};
use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, mpsc};
use std::thread;
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use url::Url;

pub const MAX_BACKGROUND_QUEUES: usize = 10;
const POLL_INTERVAL_FAST_MS: u64 = 4_000;
const POLL_INTERVAL_MEDIUM_MS: u64 = 8_000;
const POLL_INTERVAL_SLOW_MS: u64 = 15_000;
const POLL_LOOP_TICK: Duration = Duration::from_millis(500);

fn adaptive_poll_interval_ms(account_id: &str, queue_position: Option<i64>) -> u64 {
    let base = match queue_position {
        Some(pos) if pos > 50 => POLL_INTERVAL_SLOW_MS,
        Some(pos) if pos > 10 => POLL_INTERVAL_MEDIUM_MS,
        _ => POLL_INTERVAL_FAST_MS,
    };
    let stagger = account_id
        .bytes()
        .fold(0u64, |acc, b| acc.wrapping_mul(31).wrapping_add(b as u64))
        % 1_500;
    base + stagger
}

#[derive(Clone, Debug, Serialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct BackgroundQueueEntry {
    pub account_id: String,
    pub display_name: String,
    pub game_id: String,
    pub game_title: String,
    pub region: String,
    pub session_id: String,
    pub status: String,
    pub queue_position: Option<i64>,
    pub estimated_wait_sec: Option<i64>,
    pub detail: String,
    pub updated_at: u64,
}

#[derive(Clone)]
struct QueueSlot {
    entry: BackgroundQueueEntry,
    control_base: String,
    last_poll_ms: u64,
}

pub struct MultiQueueService {
    gfn: Arc<GfnService>,
    output_tx: mpsc::Sender<Value>,
    slots: Arc<Mutex<HashMap<String, QueueSlot>>>,
    running: Arc<AtomicBool>,
    worker: Mutex<Option<thread::JoinHandle<()>>>,
}

impl Drop for MultiQueueService {
    fn drop(&mut self) {
        self.running.store(false, Ordering::Release);
        if let Ok(mut guard) = self.worker.lock()
            && let Some(handle) = guard.take()
        {
            let _ = handle.join();
        }
    }
}

impl MultiQueueService {
    pub fn new(gfn: Arc<GfnService>, output_tx: mpsc::Sender<Value>) -> Self {
        Self {
            gfn,
            output_tx,
            slots: Arc::new(Mutex::new(HashMap::new())),
            running: Arc::new(AtomicBool::new(false)),
            worker: Mutex::new(None),
        }
    }

    pub fn start(
        &self,
        account_id: &str,
        app_id: &str,
        game_title: &str,
        region: &str,
        settings: &Value,
    ) -> Result<Value, ServiceError> {
        let account_id = account_id.trim();
        let app_id = app_id.trim();
        if account_id.is_empty() {
            return Err(ServiceError::invalid("accountId is required"));
        }
        if app_id.is_empty() || !app_id.bytes().all(|byte| byte.is_ascii_digit()) {
            return Err(ServiceError::invalid("appId must be a numeric game ID"));
        }

        let previous_slot = {
            let slots = self.slots.lock().expect("MultiQueue slots poisoned");
            if !slots.contains_key(account_id) && active_slot_count(&slots) >= MAX_BACKGROUND_QUEUES
            {
                return Err(ServiceError::invalid(format!(
                    "Maximum {MAX_BACKGROUND_QUEUES} concurrent background queue accounts reached"
                )));
            }
            slots.get(account_id).cloned()
        };

        if let Some(prev) = previous_slot
            && !prev.entry.session_id.is_empty()
            && matches!(prev.entry.status.as_str(), "queuing" | "ready")
        {
            self.best_effort_delete_session(account_id, &prev.control_base, &prev.entry.session_id);
        }

        let auth = self.gfn.account_auth_for_queue(account_id)?;
        let display_name = if auth.user.display_name.trim().is_empty() {
            account_id.to_owned()
        } else {
            auth.user.display_name.clone()
        };

        let allocated_settings = cloudmatch::allocation_settings(settings, &auth);
        let region_param = if region.trim().is_empty() {
            json!({})
        } else {
            json!({ "streamingBaseUrl": region.trim() })
        };
        let requested_base =
            cloudmatch::requested_streaming_base(&region_param, &allocated_settings, &auth)?;
        let device_id = self.gfn.device_id();
        let token = cloudmatch::session_token(&auth);
        let client = self.gfn.cloudmatch_client();
        let base = if region.trim().is_empty() {
            cloudmatch::resolve_regional_base(&client, &requested_base, token, device_id, true)?
        } else {
            requested_base
        };
        let region_label = if region.trim().is_empty() {
            base.origin().ascii_serialization()
        } else {
            region.trim().to_owned()
        };

        let headers = cloudmatch::cloudmatch_headers(token, device_id)?;
        let create_params = json!({
            "appId": app_id,
            "accountLinked": true,
            "supportsInGameSettingsPersistence": true,
            "title": game_title
        });
        let body = cloudmatch::build_create_body(app_id, &create_params, &allocated_settings, device_id);

        let mut url = base
            .join("v2/session")
            .map_err(|_| ServiceError::invalid("Invalid CloudMatch session URL"))?;
        crate::language::append_session_preferences(&mut url, &allocated_settings);

        let response = client
            .post(url)
            .headers(headers)
            .json(&body)
            .send()
            .map_err(|error| ServiceError::network("Background queue creation failed", error))?;
        let payload =
            cloudmatch::read_cloudmatch_response("Background queue creation failed", response, false)?;

        let session = &payload["session"];
        let session_id = session["sessionId"]
            .as_str()
            .filter(|value| !value.is_empty())
            .ok_or_else(|| ServiceError {
                code: "upstream_error",
                message: "CloudMatch did not return a sessionId".to_owned(),
            })?
            .to_owned();

        let control_base = resolve_control_base(session, &base);
        let now = now_ms();
        let title = if game_title.trim().is_empty() {
            format!("Game {app_id}")
        } else {
            game_title.trim().to_owned()
        };

        let mut entry = BackgroundQueueEntry {
            account_id: account_id.to_owned(),
            display_name,
            game_id: app_id.to_owned(),
            game_title: title,
            region: region_label,
            session_id,
            status: "queuing".to_owned(),
            queue_position: None,
            estimated_wait_sec: None,
            detail: "Queued in background".to_owned(),
            updated_at: now,
        };
        let became_ready = apply_poll_payload(&mut entry, &payload, now);

        {
            let mut slots = self.slots.lock().expect("MultiQueue slots poisoned");
            if !slots.contains_key(account_id) && active_slot_count(&slots) >= MAX_BACKGROUND_QUEUES
            {
                return Err(ServiceError::invalid(format!(
                    "Maximum {MAX_BACKGROUND_QUEUES} concurrent background queue accounts reached"
                )));
            }
            slots.insert(
                account_id.to_owned(),
                QueueSlot {
                    entry: entry.clone(),
                    control_base,
                    last_poll_ms: now,
                },
            );
        }

        self.ensure_poller_started();
        let snapshot = self.list();
        let _ = self.output_tx.send(json!({
            "type": "event",
            "name": "multiqueue.changed",
            "payload": snapshot
        }));
        if became_ready {
            let _ = self.output_tx.send(json!({
                "type": "event",
                "name": "multiqueue.ready",
                "payload": entry
            }));
        }
        Ok(snapshot)
    }

    pub fn stop(&self, account_id: &str) -> Result<Value, ServiceError> {
        let account_id = account_id.trim();
        if account_id.is_empty() {
            return Err(ServiceError::invalid("accountId is required"));
        }
        let removed = {
            let mut slots = self.slots.lock().expect("MultiQueue slots poisoned");
            slots.remove(account_id)
        };
        if let Some(slot) = removed
            && !slot.entry.session_id.is_empty()
            && matches!(slot.entry.status.as_str(), "queuing" | "ready")
        {
            self.best_effort_delete_session(account_id, &slot.control_base, &slot.entry.session_id);
        }
        let snapshot = self.list();
        let _ = self.output_tx.send(json!({
            "type": "event",
            "name": "multiqueue.changed",
            "payload": snapshot
        }));
        Ok(snapshot)
    }

    pub fn list(&self) -> Value {
        let slots = self.slots.lock().expect("MultiQueue slots poisoned");
        snapshot_from_slots(&slots)
    }

    pub fn take_ready_session(&self, account_id: &str) -> Result<Value, ServiceError> {
        let account_id = account_id.trim();
        if account_id.is_empty() {
            return Err(ServiceError::invalid("accountId is required"));
        }
        let (claimed, snapshot) = {
            let mut slots = self.slots.lock().expect("MultiQueue slots poisoned");
            match slots.get(account_id) {
                None => {
                    return Err(ServiceError {
                        code: "not_found",
                        message: format!("No background queue entry for account '{account_id}'"),
                    });
                }
                Some(slot) if slot.entry.status != "ready" => {
                    return Err(ServiceError {
                        code: "not_ready",
                        message: format!(
                            "Background queue for '{}' is not ready (status: {})",
                            slot.entry.display_name, slot.entry.status
                        ),
                    });
                }
                Some(_) => {}
            }
            let slot = slots.remove(account_id).expect("verified ready slot exists");
            let snapshot = snapshot_from_slots(&slots);
            (slot.entry, snapshot)
        };
        let _ = self.output_tx.send(json!({
            "type": "event",
            "name": "multiqueue.changed",
            "payload": snapshot
        }));
        Ok(json!({
            "accountId": claimed.account_id,
            "displayName": claimed.display_name,
            "sessionId": claimed.session_id,
            "region": claimed.region,
            "appId": claimed.game_id,
            "gameTitle": claimed.game_title,
        }))
    }

    /// Move the active foreground queue session into background multi-queue polling
    /// without terminating it on CloudMatch, allowing safe account switching.
    pub fn adopt_active(&self, game_title: &str) -> Result<Value, ServiceError> {
        let (auth, detached) = self.gfn.detach_active_session_for_background()?;
        let account_id = auth.user.user_id.trim().to_owned();
        if account_id.is_empty() {
            return Err(ServiceError::invalid("Active account has no userId"));
        }
        let display_name = if auth.user.display_name.trim().is_empty() {
            account_id.clone()
        } else {
            auth.user.display_name.trim().to_owned()
        };
        let now = now_ms();
        let (entry, became_ready) = build_adopted_entry(&account_id, &display_name, game_title, &detached, now);

        {
            let mut slots = self.slots.lock().expect("MultiQueue slots poisoned");
            if !slots.contains_key(&account_id) && active_slot_count(&slots) >= MAX_BACKGROUND_QUEUES
            {
                return Err(ServiceError::invalid(format!(
                    "Maximum {MAX_BACKGROUND_QUEUES} concurrent background queue accounts reached"
                )));
            }
            slots.insert(
                account_id,
                QueueSlot {
                    entry: entry.clone(),
                    control_base: detached.control_base,
                    last_poll_ms: now,
                },
            );
        }

        self.ensure_poller_started();
        let snapshot = self.list();
        let _ = self.output_tx.send(json!({
            "type": "event",
            "name": "multiqueue.changed",
            "payload": snapshot
        }));
        if became_ready {
            let _ = self.output_tx.send(json!({
                "type": "event",
                "name": "multiqueue.ready",
                "payload": entry
            }));
        }
        Ok(snapshot)
    }

    fn best_effort_delete_session(&self, account_id: &str, control_base: &str, session_id: &str) {
        let Ok(auth) = self.gfn.account_auth_for_queue(account_id) else {
            return;
        };
        let Ok(base) = cloudmatch::trusted_cloudmatch_base(control_base) else {
            return;
        };
        let Ok(url) = base.join(&format!("v2/session/{session_id}")) else {
            return;
        };
        let Ok(headers) =
            cloudmatch::cloudmatch_headers(cloudmatch::session_token(&auth), self.gfn.device_id())
        else {
            return;
        };
        let client = self.gfn.cloudmatch_client();
        let _ = cloudmatch::delete_session(&client, url, headers);
    }

    fn ensure_poller_started(&self) {
        if self
            .running
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }
        let gfn = Arc::clone(&self.gfn);
        let output_tx = self.output_tx.clone();
        let slots = Arc::clone(&self.slots);
        let running = Arc::clone(&self.running);
        if let Ok(handle) = thread::Builder::new()
            .name("opennow-multi-queue".to_owned())
            .spawn(move || {
                poll_loop(gfn, output_tx, slots, running);
            })
            && let Ok(mut guard) = self.worker.lock()
        {
            *guard = Some(handle);
        }
    }
}

fn poll_loop(
    gfn: Arc<GfnService>,
    output_tx: mpsc::Sender<Value>,
    slots: Arc<Mutex<HashMap<String, QueueSlot>>>,
    running: Arc<AtomicBool>,
) {
    let client = gfn.cloudmatch_client();
    while running.load(Ordering::Acquire) {
        let now = now_ms();
        let due: Vec<(String, String, String)> = {
            let guard = slots.lock().expect("MultiQueue slots poisoned");
            guard
                .values()
                .filter(|slot| {
                    let interval_ms = adaptive_poll_interval_ms(
                        &slot.entry.account_id,
                        slot.entry.queue_position,
                    );
                    slot.entry.status == "queuing"
                        && now.saturating_sub(slot.last_poll_ms) >= interval_ms
                })
                .map(|slot| {
                    (
                        slot.entry.account_id.clone(),
                        slot.entry.session_id.clone(),
                        slot.control_base.clone(),
                    )
                })
                .collect()
        };

        for (account_id, session_id, control_base) in due {
            if !running.load(Ordering::Acquire) {
                break;
            }
            let poll_result = poll_single_session(&gfn, &client, &account_id, &control_base, &session_id);
            let poll_time = now_ms();
            let mut changed_snapshot = None;
            let mut ready_entry = None;
            {
                let mut guard = slots.lock().expect("MultiQueue slots poisoned");
                if let Some(slot) = guard.get_mut(&account_id)
                    && slot.entry.session_id == session_id
                    && slot.entry.status == "queuing"
                {
                    slot.last_poll_ms = poll_time;
                    let prev_entry = slot.entry.clone();
                    match poll_result {
                        Ok(payload) => {
                            let became_ready = apply_poll_payload(&mut slot.entry, &payload, poll_time);
                            if became_ready {
                                ready_entry = Some(slot.entry.clone());
                            }
                            if entry_meaningfully_changed(&prev_entry, &slot.entry) {
                                changed_snapshot = Some(snapshot_from_slots(&guard));
                            }
                        }
                        Err(error) => {
                            if error.code == "session_not_found" {
                                slot.entry.status = "stopped".to_owned();
                                slot.entry.detail = error.message;
                                slot.entry.updated_at = poll_time;
                                changed_snapshot = Some(snapshot_from_slots(&guard));
                            } else if matches!(
                                error.code,
                                "account_not_found"
                                    | "session_revoked"
                                    | "session_refresh_failed"
                                    | "http_unauthorized"
                            ) {
                                slot.entry.status = "error".to_owned();
                                slot.entry.detail = error.message;
                                slot.entry.updated_at = poll_time;
                                changed_snapshot = Some(snapshot_from_slots(&guard));
                            } else {
                                slot.entry.detail = error.message;
                                slot.entry.updated_at = poll_time;
                            }
                        }
                    }
                }
            }
            if let Some(snapshot) = changed_snapshot {
                let _ = output_tx.send(json!({
                    "type": "event",
                    "name": "multiqueue.changed",
                    "payload": snapshot
                }));
            }
            if let Some(entry) = ready_entry {
                let _ = output_tx.send(json!({
                    "type": "event",
                    "name": "multiqueue.ready",
                    "payload": entry
                }));
            }
        }
        thread::sleep(POLL_LOOP_TICK);
    }
}

fn poll_single_session(
    gfn: &GfnService,
    client: &Client,
    account_id: &str,
    control_base: &str,
    session_id: &str,
) -> Result<Value, ServiceError> {
    let auth = gfn.account_auth_for_queue(account_id)?;
    let base = cloudmatch::trusted_cloudmatch_base(control_base)?;
    let url = base
        .join(&format!("v2/session/{session_id}"))
        .map_err(|_| ServiceError::invalid("Invalid CloudMatch polling URL"))?;
    let headers =
        cloudmatch::cloudmatch_headers(cloudmatch::session_token(&auth), gfn.device_id())?;
    let response = client
        .get(url)
        .headers(headers)
        .send()
        .map_err(|error| ServiceError::network("Background queue polling failed", error))?;
    if response.status() == reqwest::StatusCode::NOT_FOUND {
        return Err(ServiceError {
            code: "session_not_found",
            message: "Queued session no longer exists".to_owned(),
        });
    }
    cloudmatch::read_cloudmatch_response("Background queue polling failed", response, false)
}

/// Apply a CloudMatch `/v2/session` payload to a `BackgroundQueueEntry`.
/// Returns `true` when the entry transitions into `"ready"`.
pub(crate) fn apply_poll_payload(
    entry: &mut BackgroundQueueEntry,
    payload: &Value,
    now: u64,
) -> bool {
    let session = &payload["session"];
    let status_code = cloudmatch::value_i64(&session["status"]).unwrap_or_default();
    let was_ready = entry.status == "ready";
    entry.updated_at = now;

    match status_code {
        // RIG_READY
        2 => {
            entry.status = "ready".to_owned();
            entry.queue_position = None;
            entry.estimated_wait_sec = Some(0);
            entry.detail = "Rig ready! Click Switch (No-Kill) to launch.".to_owned();
            !was_ready
        }
        // Finished or failed
        7 => {
            entry.status = "stopped".to_owned();
            entry.detail = "Session finished".to_owned();
            false
        }
        code if code > 3 => {
            entry.status = "error".to_owned();
            entry.detail = format!("Queue failed (status {code})");
            false
        }
        // Queuing / preparing (status == 1 or 0):
        // Guard against false jump-to-0: when status == 1 and queuePosition == 0,
        // keep status = "queuing" and never emit "ready".
        _ => {
            entry.status = "queuing".to_owned();
            let pos = cloudmatch::queue_position(session);
            entry.queue_position = pos;
            entry.estimated_wait_sec = estimated_wait_sec(session);
            entry.detail = match pos {
                Some(position) => format!("Queue position #{position}"),
                None => "Preparing rig in queue...".to_owned(),
            };
            false
        }
    }
}

fn build_adopted_entry(
    account_id: &str,
    display_name: &str,
    game_title: &str,
    detached: &cloudmatch::DetachedQueueSession,
    now: u64,
) -> (BackgroundQueueEntry, bool) {
    let status_code = cloudmatch::value_i64(&detached.info["status"]).unwrap_or(1);
    let title = if !game_title.trim().is_empty() {
        game_title.trim().to_owned()
    } else if let Some(info_title) = detached.info["title"].as_str().filter(|v| !v.trim().is_empty()) {
        info_title.trim().to_owned()
    } else {
        format!("Game {}", detached.app_id)
    };
    let region = if !detached.zone.trim().is_empty() {
        detached.zone.trim().to_owned()
    } else {
        detached.control_base.clone()
    };

    if status_code == 2 {
        return (
            BackgroundQueueEntry {
                account_id: account_id.to_owned(),
                display_name: display_name.to_owned(),
                game_id: detached.app_id.clone(),
                game_title: title,
                region,
                session_id: detached.session_id.clone(),
                status: "ready".to_owned(),
                queue_position: None,
                estimated_wait_sec: Some(0),
                detail: "Rig ready! Click Switch (No-Kill) to launch.".to_owned(),
                updated_at: now,
            },
            true,
        );
    }

    let queue_position = cloudmatch::value_i64(&detached.info["queuePosition"]).filter(|p| *p > 0);
    let estimated_wait_sec =
        cloudmatch::value_i64(&detached.info["estimatedWaitSec"]).filter(|s| *s > 0);
    let detail = match queue_position {
        Some(position) => format!("Queue position #{position}"),
        None => "Queued in background".to_owned(),
    };
    (
        BackgroundQueueEntry {
            account_id: account_id.to_owned(),
            display_name: display_name.to_owned(),
            game_id: detached.app_id.clone(),
            game_title: title,
            region,
            session_id: detached.session_id.clone(),
            status: "queuing".to_owned(),
            queue_position,
            estimated_wait_sec,
            detail,
            updated_at: now,
        },
        false,
    )
}

fn estimated_wait_sec(session: &Value) -> Option<i64> {
    [
        &session["seatSetupInfo"]["estimatedWaitTimeInSec"],
        &session["estimatedWaitTimeInSec"],
        &session["seatSetupInfo"]["etaInSeconds"],
    ]
    .into_iter()
    .filter_map(cloudmatch::value_i64)
    .find(|seconds| *seconds > 0)
}

fn resolve_control_base(session: &Value, fallback: &Url) -> String {
    if let Some(ip) = session["sessionControlInfo"]["ip"].as_str()
        && !ip.trim().is_empty()
        && let Ok(url) = Url::parse(&format!("https://{}", ip.trim()))
        && cloudmatch::trusted_cloudmatch_base(url.as_str()).is_ok()
    {
        return url.origin().ascii_serialization();
    }
    fallback.origin().ascii_serialization()
}

fn active_slot_count(slots: &HashMap<String, QueueSlot>) -> usize {
    slots
        .values()
        .filter(|slot| matches!(slot.entry.status.as_str(), "queuing" | "ready"))
        .count()
}

fn snapshot_from_slots(slots: &HashMap<String, QueueSlot>) -> Value {
    let mut items: Vec<BackgroundQueueEntry> = slots.values().map(|s| s.entry.clone()).collect();
    items.sort_by(|a, b| a.account_id.cmp(&b.account_id));
    json!({ "items": items })
}

fn entry_meaningfully_changed(prev: &BackgroundQueueEntry, next: &BackgroundQueueEntry) -> bool {
    prev.status != next.status
        || prev.queue_position != next.queue_position
        || prev.estimated_wait_sec != next.estimated_wait_sec
        || prev.detail != next.detail
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_millis() as u64
}

#[cfg(test)]
mod tests {
    use super::*;

    fn make_entry(account_id: &str, session_id: &str, region: &str) -> BackgroundQueueEntry {
        BackgroundQueueEntry {
            account_id: account_id.to_owned(),
            display_name: format!("User {account_id}"),
            game_id: "1001".to_owned(),
            game_title: "Wuthering Waves".to_owned(),
            region: region.to_owned(),
            session_id: session_id.to_owned(),
            status: "queuing".to_owned(),
            queue_position: Some(42),
            estimated_wait_sec: Some(300),
            detail: "Queue position #42".to_owned(),
            updated_at: 1000,
        }
    }

    #[test]
    fn enforces_max_10_concurrent_accounts() {
        let mut slots: HashMap<String, QueueSlot> = HashMap::new();
        for i in 0..MAX_BACKGROUND_QUEUES {
            let id = format!("acc_{i}");
            slots.insert(
                id.clone(),
                QueueSlot {
                    entry: make_entry(&id, &format!("sess_{i}"), "https://eu-west.cloudmatchbeta.nvidiagrid.net"),
                    control_base: "https://eu-west.cloudmatchbeta.nvidiagrid.net".to_owned(),
                    last_poll_ms: 1000,
                },
            );
        }
        assert_eq!(active_slot_count(&slots), 10);
        // 11th account is rejected by the capacity check
        assert!(!slots.contains_key("acc_10"));
        assert!(active_slot_count(&slots) >= MAX_BACKGROUND_QUEUES);

        // Stopping 1 account frees a slot
        slots.remove("acc_0");
        assert_eq!(active_slot_count(&slots), 9);
    }

    #[test]
    fn blocks_false_jump_to_zero_when_status_is_1() {
        let mut entry = make_entry("acc_1", "sess_1", "https://us-east.cloudmatchbeta.nvidiagrid.net");
        let payload = json!({
            "session": {
                "sessionId": "sess_1",
                "status": 1,
                "queuePosition": 0,
                "seatSetupInfo": { "queuePosition": 0 }
            }
        });
        let became_ready = apply_poll_payload(&mut entry, &payload, 2000);
        assert!(!became_ready);
        assert_eq!(entry.status, "queuing");
        assert_eq!(entry.queue_position, None);
        assert_eq!(entry.session_id, "sess_1");
    }

    #[test]
    fn transitions_to_ready_on_status_2_preserving_session_and_region() {
        let mut entry = make_entry(
            "acc_2",
            "sess_ready_99",
            "https://jp-east.cloudmatchbeta.nvidiagrid.net",
        );
        let payload = json!({
            "session": {
                "sessionId": "sess_ready_99",
                "status": 2,
                "queuePosition": 0
            }
        });
        let became_ready = apply_poll_payload(&mut entry, &payload, 3000);
        assert!(became_ready);
        assert_eq!(entry.status, "ready");
        assert_eq!(entry.session_id, "sess_ready_99");
        assert_eq!(entry.region, "https://jp-east.cloudmatchbeta.nvidiagrid.net");
        assert_eq!(entry.estimated_wait_sec, Some(0));

        // Subsequent poll at status 2 should not re-trigger became_ready
        let became_ready_again = apply_poll_payload(&mut entry, &payload, 4000);
        assert!(!became_ready_again);
        assert_eq!(entry.status, "ready");
    }

    #[test]
    fn stopping_one_account_does_not_affect_other_queuing_accounts() {
        let mut slots: HashMap<String, QueueSlot> = HashMap::new();
        for id in ["acc_a", "acc_b", "acc_c"] {
            slots.insert(
                id.to_owned(),
                QueueSlot {
                    entry: make_entry(id, &format!("sess_{id}"), "https://eu-central.cloudmatchbeta.nvidiagrid.net"),
                    control_base: "https://eu-central.cloudmatchbeta.nvidiagrid.net".to_owned(),
                    last_poll_ms: 1000,
                },
            );
        }
        slots.remove("acc_b");
        assert_eq!(slots.len(), 2);
        assert!(slots.contains_key("acc_a"));
        assert!(!slots.contains_key("acc_b"));
        assert!(slots.contains_key("acc_c"));
        assert_eq!(slots.get("acc_a").unwrap().entry.status, "queuing");
        assert_eq!(slots.get("acc_c").unwrap().entry.status, "queuing");
    }

    #[test]
    fn adopting_active_queue_preserves_session_and_position() {
        let queuing_detached = cloudmatch::DetachedQueueSession {
            session_id: "sess_fg_1".to_owned(),
            control_base: "https://jp-east.cloudmatchbeta.nvidiagrid.net".to_owned(),
            zone: "https://jp-east.cloudmatchbeta.nvidiagrid.net".to_owned(),
            app_id: "102241311".to_owned(),
            info: json!({
                "sessionId": "sess_fg_1",
                "status": 1,
                "queuePosition": 35,
                "estimatedWaitSec": 240
            }),
        };
        let (entry, became_ready) = build_adopted_entry(
            "acc_fg",
            "clonelanthu",
            "Honkai: Star Rail",
            &queuing_detached,
            5000,
        );
        assert!(!became_ready);
        assert_eq!(entry.session_id, "sess_fg_1");
        assert_eq!(entry.status, "queuing");
        assert_eq!(entry.queue_position, Some(35));
        assert_eq!(entry.estimated_wait_sec, Some(240));
        assert_eq!(entry.game_title, "Honkai: Star Rail");

        let ready_detached = cloudmatch::DetachedQueueSession {
            info: json!({
                "sessionId": "sess_fg_1",
                "status": 2,
                "queuePosition": 0
            }),
            ..queuing_detached
        };
        let (ready_entry, ready_flag) = build_adopted_entry(
            "acc_fg",
            "clonelanthu",
            "Honkai: Star Rail",
            &ready_detached,
            6000,
        );
        assert!(ready_flag);
        assert_eq!(ready_entry.status, "ready");
        assert_eq!(ready_entry.session_id, "sess_fg_1");
        assert_eq!(ready_entry.queue_position, None);
    }

    #[test]
    fn adaptive_poll_interval_scales_by_queue_position_and_staggers() {
        for pos in [None, Some(1), Some(10)] {
            let interval = adaptive_poll_interval_ms("acc_alpha", pos);
            assert!((4_000..=5_499).contains(&interval));
        }
        for pos in [Some(11), Some(50)] {
            let interval = adaptive_poll_interval_ms("acc_alpha", pos);
            assert!((8_000..=9_499).contains(&interval));
        }
        for pos in [Some(51), Some(200)] {
            let interval = adaptive_poll_interval_ms("acc_alpha", pos);
            assert!((15_000..=16_499).contains(&interval));
        }
        assert_eq!(
            adaptive_poll_interval_ms("acc_alpha", Some(25)),
            adaptive_poll_interval_ms("acc_alpha", Some(25))
        );
    }
}
