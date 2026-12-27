// Mistcraft 协议后端（Rust / azalea）
//
// 这个后端用 azalea 的 main 分支跑 26.x 协议（当前跟到 mc26.3）。
// 定位：Go 后端管 1.20.x，Rust 后端管 26.x，Node 后端兜底更老/更杂的版本。
//
// 与前端之间走和 Go 后端完全一致的接口：stdin 读 JSON 命令，stdout 写 JSON 事件。
// 一行一个 JSON，不许有别的输出污染 stdout —— azalea 自己的日志走 stderr。

use std::collections::HashMap;
use std::io::Write;
use std::sync::{Arc, OnceLock};
use std::time::{SystemTime, UNIX_EPOCH};

use azalea::account::Account;
use azalea::prelude::*;
use azalea::{Client, ClientBuilder, Event};
use azalea_client::account::AccountTrait;
use azalea_client::local_player::{Experience, Hunger};
use azalea_entity::Position;
use serde_json::{json, Value};
use tokio::io::{AsyncBufReadExt, BufReader};
use tokio::sync::Mutex;

/// 会话 id → 已经建立的 Client。
/// 命令到来时从这里取出对应的 bot 去执行；没有就是还没连上。
/// Go 后端写下的 azalea 登录缓存路径。
///
/// 两个后端约定用同一个文件：Go 登录成功后写，Rust 连正版服时读。
/// 这样用户正版授权一次就够，切换后端不用重复登录。
fn azalea_cache_path() -> Option<std::path::PathBuf> {
    let appdata = std::env::var("APPDATA").ok()?;
    Some(
        std::path::PathBuf::from(appdata)
            .join("Mistcraft")
            .join("msa-cache")
            .join("azalea-auth.json"),
    )
}

// ── 正版认证：自己走完整条链，并把微软的原始响应暴露出来 ──
//
// 之前用的是 azalea 的 Account::with_microsoft_access_token：它每次连接都要
// 重新跑一遍 XBL → XSTS → Minecraft 兑换，而且在 api.minecraftservices.com
// 返回非 2xx 时直接丢掉响应体，只报 "error decoding response body"，
// 用户端看到的永远是「正版登录已过期」，真实原因完全不可见。
//
// 现在改成两级：
//   1. 缓存里的 MC 令牌还有效 —— 直接拿它登录，一个网络请求都不发；
//   2. 过期了 —— 用自己的代码刷新/兑换，失败时把 HTTP 状态码和微软原文带回前端。

const MS_SCOPE: &str = "XboxLive.signin offline_access";
const MS_TOKEN_URL: &str = "https://login.microsoftonline.com/consumers/oauth2/v2.0/token";

fn now_secs() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

fn clip(s: &str, n: usize) -> String {
    let total = s.chars().count();
    let head: String = s.chars().take(n).collect();
    if total > n {
        format!("{head}…")
    } else {
        head
    }
}

/// 用和 Go 后端完全相同的 client_id / 端点刷新微软令牌。
///
/// 微软的 refresh_token 绑定签发它的 client_id，azalea 内置的刷新函数用的是
/// login.live.com + 另一个 client_id，和 Go 领到的令牌根本不通用。
async fn refresh_msa_token(refresh_token: &str) -> Result<(String, String, u64), String> {
    // Client ID 只从运行环境读取，不写进仓库或发行包。
    let client_id = std::env::var("MISTCRAFT_CLIENT_ID").unwrap_or_default();
    let client_id = client_id.trim();
    if client_id.is_empty() {
        return Err("未配置微软 Client ID：请设置环境变量 MISTCRAFT_CLIENT_ID，或在本地 config.json 中填写 msaClientId".to_string());
    }
    let client = reqwest::Client::new();
    let resp = client
        .post(MS_TOKEN_URL)
        .form(&[
            ("client_id", client_id),
            ("grant_type", "refresh_token"),
            ("refresh_token", refresh_token),
            ("scope", MS_SCOPE),
        ])
        .send()
        .await
        .map_err(|e| format!("刷新微软令牌请求失败：{e}"))?;
    let status = resp.status();
    let text = resp
        .text()
        .await
        .map_err(|e| format!("读取刷新响应失败：{e}"))?;
    if !status.is_success() {
        return Err(format!("刷新微软令牌失败 HTTP {status}：{}", clip(&text, 300)));
    }
    let v: Value = serde_json::from_str(&text)
        .map_err(|e| format!("刷新响应不是合法 JSON：{e}：{}", clip(&text, 300)))?;
    let access = v["access_token"].as_str().unwrap_or("").to_string();
    if access.is_empty() {
        return Err(format!("刷新响应缺少 access_token：{}", clip(&text, 300)));
    }
    let new_refresh = v["refresh_token"]
        .as_str()
        .unwrap_or(refresh_token)
        .to_string();
    let expires_in = v["expires_in"].as_u64().unwrap_or(3600);
    Ok((access, new_refresh, expires_in))
}

struct McToken {
    access_token: String,
    expires_at: u64,
}

/// MSA → Xbox Live → XSTS → Minecraft 令牌，每一步都把原始响应保留下来。
async fn exchange_mc_token(msa_token: &str) -> Result<McToken, String> {
    let client = reqwest::Client::new();

    // 1) Xbox Live
    let resp = client
        .post("https://user.auth.xboxlive.com/user/authenticate")
        .json(&json!({
            "Properties": {
                "AuthMethod": "RPS",
                "SiteName": "user.auth.xboxlive.com",
                "RpsTicket": format!("d={msa_token}")
            },
            "RelyingParty": "http://auth.xboxlive.com",
            "TokenType": "JWT"
        }))
        .send()
        .await
        .map_err(|e| format!("Xbox Live 认证请求失败：{e}"))?;
    let status = resp.status();
    let text = resp.text().await.map_err(|e| format!("Xbox Live 响应读取失败：{e}"))?;
    if !status.is_success() {
        return Err(format!("Xbox Live 认证失败 HTTP {status}：{}", clip(&text, 300)));
    }
    let v: Value = serde_json::from_str(&text)
        .map_err(|e| format!("Xbox Live 响应格式异常：{e}：{}", clip(&text, 300)))?;
    let xbl_token = v["Token"].as_str().unwrap_or("").to_string();
    let user_hash = v["DisplayClaims"]["xui"][0]["uhs"]
        .as_str()
        .unwrap_or("")
        .to_string();
    if xbl_token.is_empty() || user_hash.is_empty() {
        return Err(format!("Xbox Live 响应缺少 Token/uhs：{}", clip(&text, 300)));
    }

    // 2) XSTS
    let resp = client
        .post("https://xsts.auth.xboxlive.com/xsts/authorize")
        .json(&json!({
            "Properties": { "SandboxId": "RETAIL", "UserTokens": [xbl_token] },
            "RelyingParty": "rp://api.minecraftservices.com/",
            "TokenType": "JWT"
        }))
        .send()
        .await
        .map_err(|e| format!("XSTS 请求失败：{e}"))?;
    let status = resp.status();
    let text = resp.text().await.map_err(|e| format!("XSTS 响应读取失败：{e}"))?;
    if !status.is_success() {
        // XErr 是微软给的具体原因（比如 2148916233 = 没买 Java 版 / 2148916238 = 未成年需要家长同意）
        return Err(format!("XSTS 授权失败 HTTP {status}：{}", clip(&text, 300)));
    }
    let v: Value = serde_json::from_str(&text)
        .map_err(|e| format!("XSTS 响应格式异常：{e}：{}", clip(&text, 300)))?;
    let xsts_token = v["Token"].as_str().unwrap_or("").to_string();
    if xsts_token.is_empty() {
        return Err(format!("XSTS 响应缺少 Token：{}", clip(&text, 300)));
    }

    // 3) Minecraft
    let resp = client
        .post("https://api.minecraftservices.com/authentication/login_with_xbox")
        .json(&json!({ "identityToken": format!("XBL3.0 x={user_hash};{xsts_token}") }))
        .send()
        .await
        .map_err(|e| format!("Minecraft 认证请求失败：{e}"))?;
    let status = resp.status();
    let text = resp.text().await.map_err(|e| format!("Minecraft 认证响应读取失败：{e}"))?;
    if !status.is_success() {
        return Err(format!("Minecraft 认证失败 HTTP {status}：{}", clip(&text, 300)));
    }
    let v: Value = serde_json::from_str(&text)
        .map_err(|e| format!("Minecraft 认证响应格式异常：{e}：{}", clip(&text, 300)))?;
    let access_token = v["access_token"].as_str().unwrap_or("").to_string();
    if access_token.is_empty() {
        return Err(format!("Minecraft 认证响应缺少 access_token：{}", clip(&text, 300)));
    }
    let expires_in = v["expires_in"].as_u64().unwrap_or(86400);
    Ok(McToken {
        access_token,
        expires_at: now_secs() + expires_in,
    })
}

/// 直接持有 Minecraft access token 的账户。
///
/// azalea 原本没有这种入口（它只接受微软令牌再自己兑换一遍），但 Account 就是
/// Arc<dyn AccountTrait>，自己实现一份即可。好处是：Go 后端换好的令牌拿来就能
/// 用，不用在 Rust 这边重复兑换，也就不会再多一次失败机会。
#[derive(Debug)]
struct DirectTokenAccount {
    username: String,
    uuid: uuid::Uuid,
    access_token: std::sync::Mutex<String>,
    certs: std::sync::Mutex<Option<azalea::auth::certs::Certificates>>,
}

impl DirectTokenAccount {
    fn new(username: String, uuid: uuid::Uuid, access_token: String) -> Self {
        Self {
            username,
            uuid,
            access_token: std::sync::Mutex::new(access_token),
            certs: std::sync::Mutex::new(None),
        }
    }
}

impl AccountTrait for DirectTokenAccount {
    fn username(&self) -> &str {
        &self.username
    }
    fn uuid(&self) -> uuid::Uuid {
        self.uuid
    }
    fn access_token(&self) -> Option<String> {
        Some(self.access_token.lock().map(|s| s.clone()).unwrap_or_default())
    }
    fn certs(&self) -> Option<azalea::auth::certs::Certificates> {
        self.certs.lock().ok().and_then(|c| c.clone())
    }
    fn set_certs(&self, certs: azalea::auth::certs::Certificates) {
        if let Ok(mut c) = self.certs.lock() {
            *c = Some(certs);
        }
    }
    fn join<'a>(
        &'a self,
        public_key: &'a [u8],
        private_key: &'a [u8; 16],
        server_id: &'a str,
        proxy: Option<reqwest::Proxy>,
    ) -> std::pin::Pin<
        Box<
            dyn std::future::Future<
                    Output = Result<(), azalea::auth::sessionserver::ClientSessionServerError>,
                > + Send
                + 'a,
        >,
    > {
        Box::pin(async move {
            let token = self
                .access_token
                .lock()
                .map(|s| s.clone())
                .unwrap_or_default();
            azalea::auth::sessionserver::join(azalea::auth::sessionserver::SessionServerJoinOpts {
                access_token: &token,
                public_key,
                private_key,
                uuid: &self.uuid,
                server_id,
                proxy,
            })
            .await
        })
    }
}

fn clients() -> &'static Mutex<HashMap<String, Client>> {
    static CLIENTS: OnceLock<Mutex<HashMap<String, Client>>> = OnceLock::new();
    CLIENTS.get_or_init(|| Mutex::new(HashMap::new()))
}

/// 真正「进入世界」的会话。
///
/// 注意不能用 clients() 里有没有记录来判断进服成功：azalea 的 Event::Init 在
/// 握手之前就触发了（此时客户端对象已建好，但服务器还没接受我们）。用它当
/// 成功标志的话，卡住检测永远不会触发，用户就只会看到界面一直转圈。
fn spawned_sessions() -> &'static Mutex<std::collections::HashSet<String>> {
    static S: OnceLock<Mutex<std::collections::HashSet<String>>> = OnceLock::new();
    S.get_or_init(|| Mutex::new(std::collections::HashSet::new()))
}

/// 用户名 → 会话 id。azalea 的 handler 只能拿到 Client，拿不到我们自己分配的
/// 会话 id，所以连接时先按用户名登记，handler 里再反查。
fn session_by_user() -> &'static Mutex<HashMap<String, String>> {
    static M: OnceLock<Mutex<HashMap<String, String>>> = OnceLock::new();
    M.get_or_init(|| Mutex::new(HashMap::new()))
}

/// 往 stdout 写一行 JSON。必须一次写完并加换行，前端是按行解析的。
fn emit(v: Value) {
    let mut out = std::io::stdout().lock();
    // 写失败说明前端已经退出了（管道断了），此时继续跑没有意义
    let _ = writeln!(out, "{}", v);
    let _ = out.flush();
}

fn emit_session(id: &str, mut obj: serde_json::Map<String, Value>) {
    obj.insert("session".to_string(), Value::String(id.to_string()));
    emit(Value::Object(obj));
}

#[derive(Clone, Component, Default)]
struct State;

// azalea 的 handler 返回值类型：prelude 里用的是 eyre::Result
type HandlerResult = anyhow::Result<()>;

async fn handle(bot: Client, event: Event, _state: State) -> HandlerResult {
    let username = bot.username();
    let session = {
        let map = session_by_user().lock().await;
        map.get(&username).cloned().unwrap_or_default()
    };
    if session.is_empty() {
        // 还没登记（理论上不会发生），直接忽略，避免把事件挂到错误的会话上
        return Ok(());
    }

    match event {
        Event::Init => {
            eprintln!("[conn] 客户端已创建（握手前） session={session}");
            clients()
                .lock()
                .await
                .insert(session.clone(), bot.clone());
            emit_session(
                &session,
                json!({ "ev": "state", "value": "login" })
                    .as_object()
                    .cloned()
                    .unwrap_or_default(),
            );
        }
        Event::Login => {
            let name = bot.username();
            emit_session(
                &session,
                json!({ "ev": "state", "value": "login", "username": name })
                    .as_object()
                    .cloned()
                    .unwrap_or_default(),
            );
            // 收到 Login 就代表服务器已经把我们放进了 Play 状态（配置阶段已完成），
            // 聊天、玩家列表、指令都能用了。Event::Spawn / Event::Tick 都要等
            // 「玩家所在区块加载完成」，有的服务器迟迟不发区块，界面就会一直
            // 停在「登录中」，观感像没连上。所以这里直接判定进服。
            eprintln!("[conn] Login 完成，判定已进服 session={session}");
            spawned_sessions().lock().await.insert(session.clone());
            emit_session(
                &session,
                json!({ "ev": "state", "value": "playing" })
                    .as_object()
                    .cloned()
                    .unwrap_or_default(),
            );
        }
        Event::Spawn => {
            eprintln!("[conn] 已进入世界（真正连上了） session={session}");
            spawned_sessions().lock().await.insert(session.clone());
            emit_session(
                &session,
                json!({ "ev": "state", "value": "playing" })
                    .as_object()
                    .cloned()
                    .unwrap_or_default(),
            );
            // 进服后立刻补一次玩家列表和状态，别等下一次 tick
            push_players(&bot, &session);
            push_status(&bot, &session);
        }
        Event::Tick => {
            // Tick 只在世界跑起来后触发。如果一直没等到 Spawn（玩家所在区块
            // 没加载），但已经能收到 Tick，说明服务器早就接受我们了，
            // 这时候直接把状态推进到 playing，别让界面一直停在「登录中」。
            if !spawned_sessions().lock().await.contains(&session) {
                eprintln!("[conn] 收到 Tick，判定已进服 session={session}");
                spawned_sessions().lock().await.insert(session.clone());
                emit_session(
                    &session,
                    json!({ "ev": "state", "value": "playing" })
                        .as_object()
                        .cloned()
                        .unwrap_or_default(),
                );
                push_players(&bot, &session);
                push_status(&bot, &session);
            }
        }
        Event::Chat(m) => {
            // 服务器一旦开口说话，说明我们已经在 Play 状态里了。
            // 用这个做「进服」判定：Event::Login 在当前 azalea 版本里不会触发，
            // Spawn/Tick 又要等区块加载，只有 Chat 是稳的。
            if !spawned_sessions().lock().await.contains(&session) {
                eprintln!("[conn] 收到服务器消息，判定已进服 session={session}");
                spawned_sessions().lock().await.insert(session.clone());
                emit_session(
                    &session,
                    json!({ "ev": "state", "value": "playing" })
                        .as_object()
                        .cloned()
                        .unwrap_or_default(),
                );
                push_players(&bot, &session);
                push_status(&bot, &session);
            }
            let (sender, content) = match m.split_sender_and_content() {
                (Some(s), c) => (s, c),
                (None, c) => (String::new(), c),
            };
            let kind = if sender.is_empty() { "system" } else { "chat" };
            emit_session(
                &session,
                json!({
                    "ev": "message",
                    "type": kind,
                    "sender": sender,
                    "plain": content,
                    "ansi": content,
                })
                .as_object()
                .cloned()
                .unwrap_or_default(),
            );
        }
        Event::AddPlayer(_) | Event::RemovePlayer(_) | Event::UpdatePlayer(_) => {
            push_players(&bot, &session);
        }
        Event::Tick => {
            // 每秒推一次坐标和状态，和 Go 后端保持同样的节奏
            if bot.ticks_connected() % 20 == 0 {
                push_position(&bot, &session);
                push_status(&bot, &session);
            }
        }
        Event::Packet(_p) => {
            // 服务器品牌等登录阶段信息 azalea 没有单独暴露成事件，
            // 这里先不解析，避免引用到不稳定的内部字段。
        }
        Event::Disconnect(reason) => {
            clients().lock().await.remove(&session);
            let text = reason
                .map(|r| r.to_string())
                .unwrap_or_else(|| "连接已断开".to_string());
            emit_session(
                &session,
                json!({ "ev": "error", "message": text })
                    .as_object()
                    .cloned()
                    .unwrap_or_default(),
            );
            emit_session(
                &session,
                json!({ "ev": "state", "value": "disconnected" })
                    .as_object()
                    .cloned()
                    .unwrap_or_default(),
            );
        }
        _ => {}
    }

    Ok(())
}

fn push_players(bot: &Client, session: &str) {
    let list: Vec<Value> = match bot.tab_list() {
        Ok(tab) => tab
            .values()
            .map(|p| {
                json!({
                    "name": p.profile.name,
                    "uuid": p.uuid.to_string(),
                    "gamemode": format!("{:?}", p.gamemode).to_lowercase(),
                    "ping": p.latency,
                    "self": p.profile.name == bot.username(),
                })
            })
            .collect(),
        Err(_) => Vec::new(),
    };
    emit_session(
        session,
        json!({ "ev": "players", "list": list })
            .as_object()
            .cloned()
            .unwrap_or_default(),
    );
}

fn push_position(bot: &Client, session: &str) {
    let pos = bot.get_component::<Position>().map(|p| **p);
    if let Some(v) = pos {
        emit_session(
            session,
            json!({
                "ev": "position",
                "x": v.x, "y": v.y, "z": v.z,
            })
            .as_object()
            .cloned()
            .unwrap_or_default(),
        );
    }
}

fn push_status(bot: &Client, session: &str) {
    let hunger = bot.hunger().ok();
    let exp = bot.experience().ok();
    emit_session(
        session,
        json!({
            "ev": "health",
            "health": 20,
            "food": hunger.as_ref().map(|h| h.food).unwrap_or(20),
            "saturation": hunger.as_ref().map(|h| h.saturation).unwrap_or(5.0),
        })
        .as_object()
        .cloned()
        .unwrap_or_default(),
    );
    emit_session(
        session,
        json!({
            "ev": "stats",
            "level": exp.as_ref().map(|e| e.level).unwrap_or(0),
            "points": exp.as_ref().map(|e| e.total).unwrap_or(0),
            "progress": exp.as_ref().map(|e| e.progress).unwrap_or(0.0),
            "gamemode": "",
            "dimension": "",
            "brand": "",
            "tps": -1.0,
            "mspt": -1.0,
        })
        .as_object()
        .cloned()
        .unwrap_or_default(),
    );
}

/// 起一条连接。每个会话一个独立 task，互不影响。
///
/// 注意用的是 spawn_local 而不是 tokio::spawn：azalea 的 Client 内部持有
/// bevy ECS 的 World（非 Send），整个 start() 的 future 因此不能跨线程。
/// 所以主程序跑在单线程 runtime + LocalSet 上。
fn spawn_session(
    session_id: String,
    host: String,
    username: String,
    auth: String,
    cache_key: String,
) {
    tokio::task::spawn_local(async move {
        let account = if auth == "microsoft" {
            // 正版登录只走「读 Go 后端写好的缓存」这一条路。
            //
            // 为什么不用 Account::microsoft_with_opts：它在缓存缺失或格式不对时会
            // 回退到 azalea 自带的交互式设备码登录，而那个函数用 println! 把
            // "Go to <url>?otc=<code> ..." 直接写到 stdout —— 我们的 stdout 是
            // JSON 协议流，混进去一行普通文本，前端解析就会出错。
            //
            // 所以这里先自己确认缓存读得到，读不到就明确报错让用户先用 Go 后端
            // 登录一次，绝不进入交互式流程。
            let cache_path = azalea_cache_path();
            let cached = match &cache_path {
                Some(p) => azalea::auth::cache::get_account_in_cache(p, &cache_key).await,
                None => None,
            };

            let Some(cached) = cached else {
                emit_session(
                    &session_id,
                    json!({
                        "ev": "error",
                        "message": "还没有正版登录记录。请先用默认后端（Go）连接一次服务器完成授权，\
                                    之后 Rust 后端会自动复用这份登录。"
                    })
                    .as_object()
                    .cloned()
                    .unwrap_or_default(),
                );
                emit_session(
                    &session_id,
                    json!({ "ev": "state", "value": "disconnected" })
                        .as_object()
                        .cloned()
                        .unwrap_or_default(),
                );
                return;
            };

            // 先看缓存里的 MC 令牌还能不能用：能用就直接构造账户，一个请求都不发。
            // 这样正常情况下的正版进服完全不依赖任何在线兑换，最稳。
            let now = now_secs();
            if cached.mca.expires_at > now + 120 && !cached.mca.data.access_token.is_empty() {
                eprintln!(
                    "[auth] 直接用缓存里的 MC 令牌登录 user={} 剩余 {}s",
                    cached.profile.name,
                    cached.mca.expires_at - now
                );
                let acc: Account = DirectTokenAccount::new(
                    cached.profile.name.clone(),
                    cached.profile.id,
                    cached.mca.data.access_token.clone(),
                )
                .into();
                acc
            } else {
                // 过期了：自己刷新微软令牌再兑换 MC 令牌。全程保留微软原文，
                // 失败时前端能看到到底是「没买游戏」「未成年要家长同意」还是网络问题。
                eprintln!("[auth] 缓存的 MC 令牌已过期，开始刷新");
                let azalea::auth::cache::CachedAccount {
                    cache_key: _,
                    msa,
                    xbl,
                    mca: _,
                    profile,
                } = cached;

                let outcome = tokio::time::timeout(std::time::Duration::from_secs(40), async {
                    let (msa_token, new_refresh, msa_expires) =
                        refresh_msa_token(&msa.data.refresh_token).await?;
                    let mc = exchange_mc_token(&msa_token).await?;
                    Ok::<_, String>((msa_token, new_refresh, msa_expires, mc))
                })
                .await;

                match outcome {
                    Ok(Ok((msa_token, new_refresh, msa_expires, mc))) => {
                        eprintln!(
                            "[auth] 令牌刷新成功，剩余 {}s",
                            mc.expires_at.saturating_sub(now_secs())
                        );
                        // 新令牌写回缓存：下次（包括 Go 后端）可以直接复用
                        if let Some(p) = &cache_path {
                            let username = profile.name.clone();
                            let player_uuid = profile.id;
                            let user_id = msa.data.user_id.clone();
                            let updated = azalea::auth::cache::CachedAccount {
                                cache_key: cache_key.clone(),
                                msa: azalea::auth::cache::ExpiringValue {
                                    expires_at: now_secs() + msa_expires,
                                    data: azalea::auth::AccessTokenResponse {
                                        token_type: "Bearer".to_string(),
                                        expires_in: msa_expires,
                                        scope: MS_SCOPE.to_string(),
                                        access_token: msa_token,
                                        refresh_token: new_refresh,
                                        user_id,
                                    },
                                },
                                xbl,
                                mca: azalea::auth::cache::ExpiringValue {
                                    expires_at: mc.expires_at,
                                    data: azalea::auth::MinecraftAuthResponse {
                                        username: username.clone(),
                                        roles: Vec::new(),
                                        access_token: mc.access_token.clone(),
                                        token_type: "Bearer".to_string(),
                                        expires_in: mc.expires_at.saturating_sub(now_secs()),
                                    },
                                },
                                profile,
                            };
                            if let Err(e) =
                                azalea::auth::cache::set_account_in_cache(p, &cache_key, updated)
                                    .await
                            {
                                eprintln!("[auth] 写回缓存失败: {e}");
                            }
                            let acc: Account =
                                DirectTokenAccount::new(username, player_uuid, mc.access_token)
                                    .into();
                            acc
                        } else {
                            let acc: Account =
                                DirectTokenAccount::new(profile.name, profile.id, mc.access_token)
                                    .into();
                            acc
                        }
                    }
                    Ok(Err(e)) => {
                        eprintln!("[auth] 令牌刷新失败: {e}");
                        emit_session(
                            &session_id,
                            json!({
                                "ev": "error",
                                "message": format!("正版登录失败：{e}")
                            })
                            .as_object()
                            .cloned()
                            .unwrap_or_default(),
                        );
                        emit_session(
                            &session_id,
                            json!({ "ev": "state", "value": "disconnected" })
                                .as_object()
                                .cloned()
                                .unwrap_or_default(),
                        );
                        return;
                    }
                    Err(_) => {
                        eprintln!("[auth] 刷新超时（40s）");
                        emit_session(
                            &session_id,
                            json!({
                                "ev": "error",
                                "message": "正版令牌刷新超时（40 秒无响应），请检查网络后重试。"
                            })
                            .as_object()
                            .cloned()
                            .unwrap_or_default(),
                        );
                        emit_session(
                            &session_id,
                            json!({ "ev": "state", "value": "disconnected" })
                                .as_object()
                                .cloned()
                                .unwrap_or_default(),
                        );
                        return;
                    }
                }
            }
        } else {
            Account::offline(&username)
        };

        session_by_user()
            .lock()
            .await
            .insert(username.clone(), session_id.clone());

        emit_session(
            &session_id,
            json!({ "ev": "state", "value": "connecting" })
                .as_object()
                .cloned()
                .unwrap_or_default(),
        );

        // start() 会一直跑到连接结束才返回
        // reconnect_after(None)：关掉 azalea 自带的自动重连。重连策略由前端统一
        // 决定（会在「版本不支持」这类确定性失败上停手），后端自己偷偷重试会让
        // 用户看到「明明报错了界面却在反复连」的怪现象。
        eprintln!(
            "[conn] 开始连接 host={host} user={username} auth={auth} session={session_id}"
        );

        // 卡住看门狗：75 秒还没进服就明确报错。
        // 之前的表现是「界面一直显示连接中，不报错也不断」，用户完全没法判断
        // 是网络慢还是死循环了。azalea 内部某一步（DNS、TCP、握手、证书、
        // 会话服务器）卡死时不会抛错，只能靠外面兜。
        let watchdog = {
            let s = session_id.clone();
            let h = host.clone();
            tokio::task::spawn_local(async move {
                tokio::time::sleep(std::time::Duration::from_secs(75)).await;
                if !spawned_sessions().lock().await.contains(&s) {
                    eprintln!("[conn] {h} 75 秒仍未进入服务器，判定卡住并报错");
                    emit_session(
                        &s,
                        json!({
                            "ev": "error",
                            "message": format!(
                                "连接 {h} 75 秒没有成功，已中止。\
                                 程序目录下的 bridge.log 里有每个阶段的详细记录。"
                            )
                        })
                        .as_object()
                        .cloned()
                        .unwrap_or_default(),
                    );
                    emit_session(
                        &s,
                        json!({ "ev": "state", "value": "disconnected" })
                            .as_object()
                            .cloned()
                            .unwrap_or_default(),
                    );
                }
            })
        };

        let _ = ClientBuilder::new()
            .set_handler(handle)
            .reconnect_after(None)
            .start(account, host.as_str())
            .await;

        watchdog.abort();
        spawned_sessions().lock().await.remove(&session_id);
        eprintln!("[conn] 连接流程结束 host={host} session={session_id}");

        clients().lock().await.remove(&session_id);
        session_by_user().lock().await.remove(&username);
    });
}

async fn cmd_connect(cmd: &Value) {
    let session = cmd["session"].as_str().unwrap_or("s1").to_string();
    let host = cmd["host"].as_str().unwrap_or("").to_string();
    let port = cmd["port"].as_i64().unwrap_or(25565);
    let version = cmd["version"].as_str().unwrap_or("").to_string();
    if host.is_empty() {
        emit_session(
            &session,
            json!({ "ev": "error", "message": "服务器地址为空" })
                .as_object()
                .cloned()
                .unwrap_or_default(),
        );
        return;
    }

    emit_session(
        &session,
        json!({ "ev": "version", "value": if version.is_empty() { "26.3" } else { &version } })
            .as_object()
            .cloned()
            .unwrap_or_default(),
    );

    // 端口是默认 25565 且主机不是 IP 时，把端口交给 azalea 自己走 SRV
    let addr = if port == 25565 {
        host.clone()
    } else {
        format!("{host}:{port}")
    };

    let username = cmd["username"].as_str().unwrap_or("Player").to_string();
    let auth = cmd["auth"].as_str().unwrap_or("offline").to_string();
    let cache_key = cmd["cacheKey"]
        .as_str()
        .or_else(|| cmd.get("username").and_then(|v| v.as_str()))
        .unwrap_or(&username)
        // 统一小写：Go 后端写 azalea 缓存时把 cache_key 归一成小写，
        // 读取时也要使用相同形式，否则精确匹配会失败。
        .to_lowercase();

    spawn_session(session, addr, username, auth, cache_key);
}

async fn cmd_chat(cmd: &Value) {
    let session = cmd["session"].as_str().unwrap_or("s1");
    let msg = cmd["message"].as_str().unwrap_or("");
    let map = clients().lock().await;
    if let Some(client) = map.get(session) {
        client.chat(msg);
    }
}

/// 执行服务器指令。
///
/// 前端发来的是不带 `/` 的纯指令文本（比如 "l zkr123"）。azalea 的
/// `Client::chat` 内部会看首字符：以 `/` 开头就发 ServerboundChatCommand，
/// 否则发普通聊天，所以这里补上 `/` 再交给它。
///
/// 之前命令分发里压根没有 "command" 分支，前端发的指令全被 `_ => {}` 吞掉，
/// 表现就是「离线账号输 /l 密码没反应」。
async fn cmd_command(cmd: &Value) {
    let session = cmd["session"].as_str().unwrap_or("s1");
    let text = cmd["text"].as_str().unwrap_or("");
    if text.is_empty() {
        return;
    }
    let full = if text.starts_with('/') {
        text.to_string()
    } else {
        format!("/{text}")
    };
    let map = clients().lock().await;
    if let Some(client) = map.get(session) {
        client.chat(full);
    }
}

async fn cmd_disconnect(cmd: &Value) {
    let session = cmd["session"].as_str().unwrap_or("s1");
    let mut map = clients().lock().await;
    if let Some(client) = map.remove(session) {
        client.disconnect();
    }
}

// ── Server List Ping ──
// 不用 azalea 的 StatusResponse 结构体：它按字段名严格解码，服务器多塞一个
// 未知字段（比如 Paper 的 preventsChatReports）就整个失败。
// 这里只借用 azalea 的 SRV 解析，协议部分手写、响应 JSON 原样返回，
// 这样任何服务端软件加的字段都不会影响查询。
// 这段协议从 1.7 到 26.x 一直没变过。

fn put_varint(buf: &mut Vec<u8>, mut v: i32) {
    loop {
        let mut b = (v & 0x7F) as u8;
        v = ((v as u32) >> 7) as i32;
        if v != 0 {
            b |= 0x80;
        }
        buf.push(b);
        if v == 0 {
            break;
        }
    }
}

fn put_string(buf: &mut Vec<u8>, s: &str) {
    put_varint(buf, s.len() as i32);
    buf.extend_from_slice(s.as_bytes());
}

async fn read_varint_async<R: tokio::io::AsyncRead + Unpin>(r: &mut R) -> anyhow::Result<i32> {
    use tokio::io::AsyncReadExt;
    let mut result: i32 = 0;
    let mut shift = 0;
    loop {
        let b = r.read_u8().await?;
        result |= ((b & 0x7F) as i32) << shift;
        if b & 0x80 == 0 {
            break;
        }
        shift += 7;
        if shift > 35 {
            anyhow::bail!("VarInt 过长");
        }
    }
    Ok(result)
}

fn read_varint_cursor(cur: &mut std::io::Cursor<&[u8]>) -> anyhow::Result<i32> {
    use std::io::Read;
    let mut result: i32 = 0;
    let mut shift = 0;
    loop {
        let mut b = [0u8; 1];
        cur.read_exact(&mut b)?;
        result |= ((b[0] & 0x7F) as i32) << shift;
        if b[0] & 0x80 == 0 {
            break;
        }
        shift += 7;
        if shift > 35 {
            anyhow::bail!("VarInt 过长");
        }
    }
    Ok(result)
}

/// 连上服务器：优先 IPv4，失败依次回退。
/// azalea 的 resolve 只返回一个地址，同时有 AAAA 和 A 记录
/// 的域名一旦选中 IPv6、而本机 IPv6 又不通，就直接报 10051（网络不可达），
/// 原生客户端则会继续试 IPv4。
async fn connect_any(server_addr: &azalea_protocol::address::ServerAddr) -> anyhow::Result<tokio::net::TcpStream> {
    let resolved = azalea_protocol::resolve::resolve_address(server_addr)
        .await
        .map_err(|e| anyhow::anyhow!("域名解析失败: {e}"))?;

    let mut targets = vec![resolved];
    if resolved.is_ipv6() {
        if let Ok(addrs) = tokio::net::lookup_host((server_addr.host.as_str(), resolved.port())).await {
            for a in addrs {
                if a.is_ipv4() && !targets.contains(&a) {
                    targets.push(a);
                }
            }
        }
    }
    // IPv4 排前面（很多机器 IPv6 只配了半截，连出去不通）
    targets.sort_by_key(|a| if a.is_ipv4() { 0 } else { 1 });

    let connect_timeout = std::time::Duration::from_secs(6);
    let mut last_err = String::from("没有可用地址");
    for addr in targets {
        match tokio::time::timeout(connect_timeout, tokio::net::TcpStream::connect(addr)).await {
            Ok(Ok(s)) => return Ok(s),
            Ok(Err(e)) => last_err = format!("{addr} -> {e}"),
            Err(_) => last_err = format!("{addr} -> 连接超时"),
        }
    }
    anyhow::bail!("连接失败: {last_err}")
}

/// 完整走一遍 status 流程，返回服务器给的原始 JSON
async fn ping_raw(addr_str: &str) -> anyhow::Result<Value> {
    use azalea_protocol::address::ServerAddr;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    let server_addr: ServerAddr = addr_str
        .parse()
        .map_err(|_| anyhow::anyhow!("地址格式不对: {addr_str}"))?;
    // azalea 的 resolve 会在端口为 25565 且主机不是 IP 时查 _minecraft._tcp SRV
    let mut stream = connect_any(&server_addr).await?;

    // handshake，next_state=1 表示接下来要查状态
    let mut hs = Vec::new();
    put_varint(&mut hs, 0x00);
    put_varint(&mut hs, azalea_protocol::packets::PROTOCOL_VERSION);
    put_string(&mut hs, &server_addr.host);
    hs.extend_from_slice(&server_addr.port.to_be_bytes());
    put_varint(&mut hs, 1);
    let mut frame = Vec::new();
    put_varint(&mut frame, hs.len() as i32);
    frame.extend_from_slice(&hs);
    stream.write_all(&frame).await?;

    // status request（空包）
    let mut req = Vec::new();
    put_varint(&mut req, 1);
    put_varint(&mut req, 0x00);
    stream.write_all(&req).await?;

    let read_timeout = std::time::Duration::from_secs(8);
    let len = tokio::time::timeout(read_timeout, read_varint_async(&mut stream))
        .await
        .map_err(|_| anyhow::anyhow!("读取响应超时"))??;
    if len <= 0 || len > 4 * 1024 * 1024 {
        anyhow::bail!("响应长度异常: {len}");
    }
    let mut body = vec![0u8; len as usize];
    tokio::time::timeout(read_timeout, stream.read_exact(&mut body))
        .await
        .map_err(|_| anyhow::anyhow!("读取响应超时"))??;

    // body = VarInt 包ID + String(JSON)
    let mut cur = std::io::Cursor::new(body.as_slice());
    let _pid = read_varint_cursor(&mut cur)?;
    let strlen = read_varint_cursor(&mut cur)?;
    if strlen < 0 {
        anyhow::bail!("JSON 长度为负: {strlen}");
    }
    let start = cur.position() as usize;
    let end = start + strlen as usize;
    if end > body.len() {
        anyhow::bail!("JSON 长度越界: {strlen} > {}", body.len() - start);
    }
    let text = std::str::from_utf8(&body[start..end])?;
    Ok(serde_json::from_str(text)?)
}

async fn cmd_ping(cmd: &Value) {
    let host = cmd["host"].as_str().unwrap_or("").to_string();
    let port = cmd["port"].as_i64().unwrap_or(25565);
    let key = cmd["key"]
        .as_str()
        .map(|s| s.to_string())
        .unwrap_or_else(|| format!("{host}:{port}"));

    if host.is_empty() {
        emit(json!({
            "ev": "pong", "ok": false, "key": key, "latency": -1,
            "error": "服务器地址为空"
        }));
        return;
    }

    // 端口是 25565 时只给域名，让 resolve 按原生客户端规则查 SRV；
    // 非默认端口才显式拼上端口。
    let addr = if port == 25565 {
        host.clone()
    } else {
        format!("{host}:{port}")
    };

    let start = std::time::Instant::now();
    match ping_raw(&addr).await {
        Ok(data) => {
            let latency = start.elapsed().as_millis() as i64;
            emit(json!({
                "ev": "pong", "ok": true, "key": key,
                "latency": latency, "data": data
            }));
        }
        Err(e) => {
            emit(json!({
                "ev": "pong", "ok": false, "key": key, "latency": -1,
                "error": e.to_string()
            }));
        }
    }
}

#[tokio::main(flavor = "current_thread")]
async fn main() {
    // azalea 的 Client 不是 Send，所有会话任务都必须在同一个线程上跑，
    // 所以用 LocalSet 而不是多线程 runtime。
    let local = tokio::task::LocalSet::new();
    local
        .run_until(async {
            run_loop().await;
        })
        .await;
}

async fn run_loop() {
    // 日志走 stderr：stdout 是给前端的 JSON 协议流，绝不能混进别的东西。
    // 默认只看连接/认证相关的 info，排查问题时设 RUST_LOG=debug 再启动。
    let _ = tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env().unwrap_or_else(|_| {
                // 连接阶段要能看到 DNS/SRV、TCP、握手、认证、配置每一步；
                // 但进服后的游戏包（方块更新、进度、实体）量极大，debug 全开会
                // 把日志刷成几 MB，所以 packet 层压回 info。
                tracing_subscriber::EnvFilter::new(
                    "warn,\
                     azalea_client=info,\
                     azalea_client::plugins::connection=debug,\
                     azalea_client::plugins::login=debug,\
                     azalea_client::plugins::join=debug,\
                     azalea_auth=debug,\
                     azalea_protocol=debug,\
                     azalea_net=debug",
                )
            }),
        )
        .with_writer(std::io::stderr)
        .try_init();
    emit(json!({
        "ev": "ready",
        "backend": "rust",
        "versions": ["26.3"],
        // tabcomplete 没实现（azalea 没暴露补全 API），别谎报
        "capabilities": ["connect", "chat", "command", "players", "ping", "login"],
    }));

    let stdin = BufReader::new(tokio::io::stdin());
    let mut lines = stdin.lines();
    while let Ok(Some(line)) = lines.next_line().await {
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        let cmd: Value = match serde_json::from_str(line) {
            Ok(v) => v,
            Err(_) => continue,
        };
        match cmd["cmd"].as_str().unwrap_or("") {
            "connect" => cmd_connect(&cmd).await,
            "chat" => cmd_chat(&cmd).await,
            "command" => cmd_command(&cmd).await,
            "disconnect" => cmd_disconnect(&cmd).await,
            "ping" => cmd_ping(&cmd).await,
            "login" => {
                // 设备码登录只有 Go 后端实现（它还负责写 azalea 缓存）。
                // 前端现在会自己切到 Go 再发 login，这里只是兜底。
                let session = cmd["session"].as_str().unwrap_or("main");
                emit_session(
                    session,
                    json!({
                        "ev": "error",
                        "message": "当前是 Rust 协议后端，不支持设备码登录。\
                                    请切回 Go 后端（版本选 1.20.1 或 auto）授权一次。"
                    })
                    .as_object()
                    .cloned()
                    .unwrap_or_default(),
                );
            }
            "quit" => break,
            _ => {}
        }
    }
}
