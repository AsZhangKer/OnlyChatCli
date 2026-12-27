/**
 * mccli 协议后端（多会话版）
 * ================
 * 职责：用 mineflayer / node-minecraft-protocol 承担全部协议工作（加密、压缩、
 *      版本差异、认证），把结果转成 NDJSON 事件流给 C++ 前端。
 *
 * 通信约定：
 *   - stdout 只输出 NDJSON，一行一个 JSON 对象，绝不夹杂其他内容
 *   - stdin  读 NDJSON 命令，一行一个
 *   - 所有日志走 stderr
 *
 * 多会话：
 *   同一个进程里可以同时挂多个连接（前台一个 + 后台若干个）。每条命令可带
 *   "session" 字段指明归属，事件回包原样带上同一个 session，前端据此分流。
 *   不带 session 时落到默认会话 "main"，兼容旧的单会话用法。
 *
 * 之所以不让 C++ 直接实现协议：
 *   1. Minecraft 协议在 C++ 生态没有可用的成熟库（Rust 有 azalea、Java 有
 *      MCProtocolLib、JS 有 PrismarineJS，C++ 是空白）
 *   2. 1.20.1 与 1.21.4 之间横跨 configuration 状态引入、物品数据组件化、
 *      聊天组件改 NBT 编码三个断层，手写两套包表错误率极高
 *   3. mineflayer 生态已经把 1.8~1.21.x 的差异全部吃掉了
 */

import mineflayer from 'mineflayer'
import mcDataLoader from 'minecraft-data'
import prismarineChat from 'prismarine-chat'
import path from 'path'
import { createInterface } from 'readline'
import { createRequire } from 'module'

// prismarine-auth 是 CJS 包，用 require 取命名导出最稳
const require = createRequire(import.meta.url)
const { Authflow, Titles } = require('prismarine-auth')

// ───────────────────────────── IO ─────────────────────────────
// 把 stdout 保护起来：任何库的 console.log 都不能污染 NDJSON 流
const rawWrite = process.stdout.write.bind(process.stdout)
const stderrWrite = process.stderr.write.bind(process.stderr)

process.stdout.write = ((chunk, enc, cb) => {
  // 允许我们自己通过 emit() 写入，其他来源重定向到 stderr
  return stderrWrite(chunk, enc, cb)
})
console.log = (...a) => stderrWrite(`[bridge:log] ${a.join(' ')}\n`)
console.info = console.log
console.warn = (...a) => stderrWrite(`[bridge:warn] ${a.join(' ')}\n`)

function emit(obj) {
  // 进程退出阶段 stdout 可能已关闭，写入会抛错；这里必须吞掉，
  // 否则 uncaughtException 处理器再次 emit 会造成无限递归刷屏。
  try {
    if (!process.stdout.writable) return
    rawWrite(JSON.stringify(obj) + '\n')
  } catch {
    /* ignore */
  }
}

// ─────────────────────────── 日志 ───────────────────────────
// 日志走 stderr，被前端重定向到 bridge.log。
// 级别由环境变量 MISTCRAFT_LOG 控制：error / warn / info / debug（默认）/ trace
const LOG_LEVELS = { error: 0, warn: 1, info: 2, debug: 3, trace: 4 }
const LOG_LEVEL = (process.env.MISTCRAFT_LOG || 'debug').toLowerCase()
const LOG_THRESHOLD = LOG_LEVELS[LOG_LEVEL] ?? 3

// 把对象安全地转成一行 JSON：截断长字符串、防循环引用、token 脱敏
function safeJson(value, maxLen = 2000) {
  const seen = new WeakSet()
  let s
  try {
    s = JSON.stringify(value, (key, v) => {
      if (typeof v === 'string') {
        if (/^ey[A-Za-z0-9._-]{40,}$/.test(v)) return `<jwt:${v.length}>`
        if (v.length > 400) return v.slice(0, 400) + `...(${v.length})`
        return v
      }
      if (typeof v === 'bigint') return v.toString()
      if (v && typeof v === 'object') {
        if (seen.has(v)) return '<circular>'
        seen.add(v)
      }
      return v
    })
  } catch {
    s = String(value)
  }
  if (s == null) s = 'null'
  if (s.length > maxLen) s = s.slice(0, maxLen) + `...(len=${s.length})`
  return s
}

function logAt(level, tag, msg, data) {
  if ((LOG_LEVELS[level] ?? 2) > LOG_THRESHOLD) return
  // 本地时间，和 client.log 的格式保持一致
  const d = new Date()
  const p2 = (n) => String(n).padStart(2, '0')
  const ts = `${d.getFullYear()}-${p2(d.getMonth() + 1)}-${p2(d.getDate())} ` +
    `${p2(d.getHours())}:${p2(d.getMinutes())}:${p2(d.getSeconds())}.` +
    `${String(d.getMilliseconds()).padStart(3, '0')}`
  let line = `[${ts}] [${level}] [${tag}] ${msg}`
  if (data !== undefined) line += ' ' + (typeof data === 'string' ? data : safeJson(data))
  try {
    stderrWrite(line + '\n')
  } catch {
    /* ignore */
  }
}

// 兼容旧调用：log(...) 就当作 info
function log(...a) {
  logAt('info', 'bridge', a.map((x) => (typeof x === 'string' ? x : safeJson(x))).join(' '))
}

// 父进程关闭管道后，写入会异步触发 EPIPE。不挂监听器的话 Node 会抛
// uncaughtException，而处理器又要往同一个已关闭的管道写，形成刷屏。
process.stdout.on('error', () => {})
process.stderr.on('error', () => {})

// ─────────────────────────── 会话管理 ───────────────────────────
const DEFAULT_SESSION = 'main'

// 微软 OAuth 的 client id 只从运行环境读取，不写进仓库或发行包。
// MISTCRAFT_CLIENT_ID 指定主 ID；可选的 MISTCRAFT_FALLBACK_CLIENT_ID 作为后备。
const CLIENT_ID = (process.env.MISTCRAFT_CLIENT_ID || '').trim()
const FALLBACK_CLIENT_ID = (process.env.MISTCRAFT_FALLBACK_CLIENT_ID || '').trim()
let activeClientId = CLIENT_ID      // 本次进程实际在用的 id（登录成功后固定下来）

/**
 * client id 分两类，走的 OAuth 流程不一样：
 *   - 000000004... 这种是老的 MSA 应用，走 live 流程（login.live.com）
 *   - GUID 形式的是 Azure 应用，必须走 msal 流程，否则报 invalid_scope
 */
function flowFor(clientId) {
  return String(clientId).startsWith('00000000') ? 'live' : 'msal'
}

/**
 * 设备码回调的字段名两套流程不一样：
 *   live: snake_case（user_code / verification_uri / expires_in）
 *   msal: camelCase（userCode / verificationUri / expiresIn）
 * 统一成前端认识的结构。
 */
function normalizeDeviceCode(data) {
  if (!data) return { userCode: '', url: 'https://microsoft.com/link', expiresIn: 900, message: '' }
  return {
    userCode: data.user_code ?? data.userCode ?? '',
    url: data.verification_uri ?? data.verificationUri ?? 'https://microsoft.com/link',
    expiresIn: data.expires_in ?? data.expiresIn ?? 900,
    message: data.message ?? ''
  }
}

/** 一个会话 = 一条独立的服务器连接（一个 bot） */
const sessions = new Map()

function sessionOf(id) {
  const key = (id === undefined || id === null || id === '') ? DEFAULT_SESSION : String(id)
  let s = sessions.get(key)
  if (!s) {
    s = {
      id: key,
      bot: null,
      connecting: false,
      tabTxId: 1,
      pendingTabs: new Map(),
      timers: new Set(),
      lastPosSent: 0
    }
    sessions.set(key, s)
  }
  return s
}

function trackTimer(s, timer) {
  if (timer) s.timers.add(timer)
  return timer
}

function clearTimers(s) {
  for (const t of s.timers) {
    try {
      clearInterval(t)
      clearTimeout(t)
    } catch {
      /* ignore */
    }
  }
  s.timers.clear()
}

/** 带会话标识的事件 */
function emitS(s, obj) {
  emit({ ...obj, session: s.id })
}

/**
 * 把聊天组件（对象/JSON 字符串/纯文本）转成可读文本。
 * 服务端踢人时下发的 reason 是聊天组件，直接 JSON.stringify 会把
 * {"extra":[{...}]} 原样丢到界面上，必须解析成人话。
 */
function chatToPlain(content, version) {
  if (content == null) return ''
  let value = content
  if (typeof value === 'string') {
    const trimmed = value.trim()
    if (trimmed.startsWith('{') || trimmed.startsWith('[')) {
      try {
        value = JSON.parse(trimmed)
      } catch {
        return content
      }
    } else if (trimmed.startsWith('"')) {
      try {
        value = JSON.parse(trimmed)
      } catch {
        return content
      }
    } else {
      return content
    }
  }
  try {
    const ChatMessage = prismarineChat(version || '1.21.4')
    return new ChatMessage(value).toString()
  } catch {
    try {
      return JSON.stringify(value)
    } catch {
      return String(content)
    }
  }
}

// ─────────────────────────── 工具函数 ───────────────────────────

/** 把 mineflayer 的位置对象转成协议用的 {x,y,z} 整数坐标 */
function toBlockPos(pos) {
  if (!pos) return { x: 0, y: 0, z: 0 }
  return {
    x: Math.floor(pos.x),
    y: Math.floor(pos.y),
    z: Math.floor(pos.z)
  }
}

/**
 * 解析 "1.20.1" / "1.21.4" 这种版本串成 {major, minor, patch}
 * 返回 null 表示无法解析（比如传了 auto）
 */
function parseVersion(v) {
  const m = /^(\d+)\.(\d+)(?:\.(\d+))?$/.exec(String(v ?? ''))
  if (!m) return null
  return {
    major: Number(m[1]),
    minor: Number(m[2]),
    patch: Number(m[3] ?? 0)
  }
}

/** 版本是否 >= 指定版本 */
function versionAtLeast(v, major, minor, patch = 0) {
  const p = parseVersion(v)
  if (!p) return false
  if (p.major !== major) return p.major > major
  if (p.minor !== minor) return p.minor > minor
  return p.patch >= patch
}

// ─────────────────────────── 聊天消息 ───────────────────────────

/**
 * 把 prismarine-chat 的消息对象转成前端能直接用的结构。
 * 同时给出 ansi（带颜色）和 plain（纯文本），前端自己选。
 */
function serializeMessage(jsonMsg, position, sender) {
  let ansi = ''
  let plain = ''
  try {
    ansi = jsonMsg.toAnsi ? jsonMsg.toAnsi() : String(jsonMsg)
  } catch {
    ansi = ''
  }
  try {
    plain = jsonMsg.toString ? jsonMsg.toString() : String(jsonMsg)
  } catch {
    plain = ansi.replace(/\x1b\[[0-9;]*m/g, '')
  }
  // position: 'chat' | 'system' | 'game_info'
  // game_info 就是物品栏上方那行 action bar
  let type = 'system'
  if (position === 'chat') type = 'chat'
  else if (position === 'game_info') type = 'actionbar'

  return {
    type,
    ansi,
    plain,
    sender: sender ?? null,
    // 附上原始 JSON，前端以后想做富文本渲染可以用
    json: (() => {
      try {
        return jsonMsg.toJSON ? jsonMsg.toJSON() : null
      } catch {
        return null
      }
    })()
  }
}

// ─────────────────────────── 玩家列表 ───────────────────────────

function serializePlayers(s) {
  const bot = s.bot
  if (!bot || !bot.players) return []
  const list = []
  for (const name of Object.keys(bot.players)) {
    const p = bot.players[name]
    if (!p) continue
    list.push({
      name: p.username ?? name,
      uuid: p.uuid ?? null,
      ping: typeof p.ping === 'number' ? p.ping : -1,
      gamemode: p.gamemode ?? null,
      // bot.entity 是自己
      self: !!(bot.entity && p.entity === bot.entity)
    })
  }
  // 按名字排序，自己放最前
  list.sort((a, b) => {
    if (a.self !== b.self) return a.self ? -1 : 1
    return String(a.name).localeCompare(String(b.name))
  })
  return list
}

function pushPlayers(s) {
  emitS(s, { ev: 'players', list: serializePlayers(s) })
}

// ─────────────────────────── 连接 ───────────────────────────

function disconnect(s, silent = false) {
  s.connecting = false // 无论当前有没有 bot，都要把「连接中」标志清掉
  clearTimers(s)
  s.pendingTabs.clear()
  const b = s.bot
  s.bot = null
  if (!b) {
    if (!silent) emitS(s, { ev: 'state', value: 'disconnected' })
    return
  }
  try {
    b.quit('mccli disconnect')
  } catch (e) {
    log('quit failed:', e.message)
  }
  if (!silent) emitS(s, { ev: 'state', value: 'disconnected' })
}

/** ping 一次服务器拿状态（异步版，供版本探测用） */
function pingAsync(host, port) {
  return new Promise((resolve, reject) => {
    import('minecraft-protocol').then((nmp) => {
      const proto = nmp.default ?? nmp
      proto.ping({ host, port }, (err, res) => (err ? reject(err) : resolve(res)))
    }).catch(reject)
  })
}

/**
 * 决定用哪个版本连接。
 *
 * 手动指定了版本就完全按用户选的来（包括 26.x），不做任何自动降级——
 * 26.x 服务器上的解析问题由 installPacketGuard 在包级别兜住。
 * auto 时 ping 一次只为把协议号写进日志，选版本仍交给 nmp。
 */
/** 按包 id 查 toClient 包名，用于日志定位 */
function packetNameById(version, id) {
  try {
    const data = mcDataLoader(version)
    const types = data?.protocol?.play?.toClient?.types
    const def = types?.packet
    const mapper = def?.[1]?.[0]?.type?.[1]
    const mappings = mapper?.mappings
    if (!mappings) return '?'
    return mappings[String(id)] ?? '?'
  } catch {
    return '?'
  }
}

/** 读一个 varint（包 id） */
function readVarint(buffer) {
  let value = 0
  let shift = 0
  for (let i = 0; i < buffer.length && i < 5; ++i) {
    const b = buffer[i]
    value |= (b & 0x7f) << shift
    if ((b & 0x80) === 0) return value
    shift += 7
  }
  return -1
}

/**
 * 包解析守卫。
 *
 * nmp 的帧切分按长度前缀做，每个包是独立 buffer，所以「单个包解析失败」
 * 并不会影响后续包的边界——只要不让这个异常把整条连接拆掉就行。
 *
 * 1.21.9+ 的老版本 protodef 定义在某些包上会错位（例如把聊天字符串当成
 * int_array 的长度），以前这种错误会一路冒泡到 client.on('error') 并断开连接，
 * 表现就是「进游戏不到一秒就掉线、发什么都无效」。
 * 这里把坏包丢掉、记下包 id 和名字，连接继续跑。
 */
function installPacketGuard(client, version) {
  if (!client || typeof client.setSerializer !== 'function') return

  const patch = (deser, state) => {
    if (!deser || typeof deser.parsePacketBuffer !== 'function' || deser.__guarded) return
    deser.__guarded = true
    logAt('debug', 'packet', `guard installed for state=${state}`)
    const orig = deser.parsePacketBuffer.bind(deser)
    deser.parsePacketBuffer = (buffer) => {
      try {
        return orig(buffer)
      } catch (e) {
        const id = readVarint(buffer)
        const name = packetNameById(client.version || version, id)
        logAt('error', 'packet', `parse failed, skipped id=${id} name=${name} state=${state}`, {
          length: buffer.length,
          hex: buffer.slice(0, 96).toString('hex'),
          err: e.message
        })
        // 交回一个「空包」，让解析流继续；帧边界由 splitter 保证，不会串包
        return { data: { name: '__parse_error__', params: {} }, metadata: { size: buffer.length } }
      }
    }
  }

  const origSet = client.setSerializer.bind(client)
  client.setSerializer = (state) => {
    origSet(state)
    patch(client.deserializer, state)
  }
  // 当前已经建好的那个也补上
  patch(client.deserializer, client.protocolState || '?')
}

async function resolveVersion(host, port, requested, s) {
  const manual = requested && requested !== 'auto' ? String(requested) : ''
  if (manual) {
    logAt('info', 'probe', `手动指定版本 ${manual}`)
    return manual
  }
  // auto：探测一次只为把协议号写进日志，不改变用户选的版本策略
  try {
    const res = await pingAsync(host, port)
    logAt('debug', 'probe', `${host}:${port} status`, res)
    const protocol = Number(res?.version?.protocol ?? 0)
    logAt('info', 'probe', `protocol=${protocol}，交给 nmp 按协议号自动选择`)
  } catch (e) {
    logAt('warn', 'probe', `探测失败，回退自动：${e.message}`)
  }
  return false
}

function connect(cmd) {
  const s = sessionOf(cmd.session)
  // 旧连接还在（上一次断开还没走完）时，先强制收掉再建新的，
  // 避免出现「连接已经存在，先断开」这种用户看得莫名其妙的状态。
  if (s.bot || s.connecting) {
    const old = s.bot
    s.bot = null
    s.connecting = false
    clearTimers(s)
    s.pendingTabs.clear()
    if (old) {
      try {
        old.quit('reconnect')
      } catch {
        /* ignore */
      }
    }
    emitS(s, { ev: 'log', level: 'warn', text: '已清理上一次的连接，重新建立' })
  }

  const host = String(cmd.host ?? '').trim()
  if (!host) {
    emitS(s, { ev: 'error', message: '服务器地址为空' })
    return
  }
  const port = Number(cmd.port ?? 25565) || 25565
  const username = String(cmd.username ?? 'mccli').trim() || 'mccli'
  const auth = cmd.auth === 'microsoft' ? 'microsoft' : 'offline'

  s.connecting = true
  emitS(s, { ev: 'state', value: 'connecting' })
  logAt('info', 'connect', `session=${s.id}`, {
    host,
    port,
    username,
    auth,
    version: cmd.version ?? 'auto',
    cacheKey: cmd.cacheKey ?? username
  })

  return (async () => {
    const versionOpt = await resolveVersion(host, port, cmd.version, s)
    startBot(s, {
      host, port, username, auth, versionOpt,
      cacheKey: cmd.cacheKey, rawCacheKey: cmd.cacheKey
    })
  })()
}

function startBot(s, opts) {
  const { host, port, username, auth, versionOpt } = opts
  emitS(s, {
    ev: 'log',
    level: 'info',
    text: `连接 ${host}:${port} 用户=${username} 认证=${auth} 版本=${versionOpt || '自动探测'}`
  })

  // 正版账户的 token 缓存按账户名分目录，多账户互不覆盖
  const cacheName = String(opts.cacheKey ?? username).replace(/[^a-zA-Z0-9._@-]/g, '_')
  const profilesFolder = path.join(
    process.env.APPDATA || process.cwd(), 'Mistcraft', 'msa-cache', cacheName
  )

  const options = {
    host,
    port,
    username,
    auth,
    version: versionOpt,
    // 微软认证用的应用 ID（client id）与设备码流程
    authTitle: activeClientId,
    deviceType: 'Nintendo',
    flow: flowFor(activeClientId),
    // 微软认证：把 device code 回调透传出来，前端在 TUI 里显示给用户
    onMsaCode: (data) => {
      const code = normalizeDeviceCode(data)
      emitS(s, {
        ev: 'msa_code',
        userCode: code.userCode,
        url: code.url,
        expiresIn: code.expiresIn,
        message: code.message
      })
    },
    // 同一次运行的 token 缓存目录，避免每次都要重新授权
    profilesFolder,
    // 关掉聊天签名。
    //
    // 1.19+ 的客户端可以走「签名聊天」，但签名报文的结构随版本变动很大
    // （1.21.5 加 checksum、1.21.9 又改），mineflayer 对很新的版本经常对不上，
    // 结果是服务端收到一个字段不匹配的包，直接丢弃——表现就是「能看见别人说话，
    // 自己发的没反应」，而且客户端不报错。
    // 离线模式没有 profileKeys，本来就走未签名通道，所以在同一台服务器上正常。
    // 这里统一关掉签名，让正版也走未签名通道（离线服务器普遍接受未签名消息）。
    disableChatSigning: true,
    // 减少不必要的数据处理
    viewDistance: 'tiny',
    // 关掉一些纯视觉插件，降低负载（保留 chat/health/entities 等）
    plugins: {
      anvil: false,
      book: false,
      boss_bar: false,
      command_block: false,
      craft: false,
      creative: false,
      enchantment_table: false,
      experience: false,
      explosion: false,
      fishing: false,
      furnace: false,
      painting: false,
      particle: false,
      place_block: false,
      place_entity: false,
      rain: false,
      scoreboard: false,
      sound: false,
      spawn_point: false,
      time: false,
      title: false,
      villager: false
    }
  }

  let b
  logAt('info', 'bot', `createBot ${host}:${port} version=${versionOpt || 'auto'} auth=${auth}`)
  logAt('debug', 'bot', 'options', {
    host,
    port,
    username,
    auth,
    version: versionOpt,
    authTitle: options.authTitle,
    flow: options.flow,
    disableChatSigning: options.disableChatSigning,
    profilesFolder
  })
  try {
    b = mineflayer.createBot(options)
  } catch (e) {
    logAt('error', 'bot', 'createBot failed', { message: e?.message, stack: e?.stack })
    s.connecting = false
    emitS(s, { ev: 'error', message: `创建客户端失败: ${e.message}` })
    emitS(s, { ev: 'state', value: 'disconnected' })
    return
  }
  s.bot = b
  logAt('info', 'bot', 'bot created')
  // 丢弃解析失败的单个包，不让它把连接拆掉（1.21.9+ 的老定义会在某些包上错位）
  installPacketGuard(b._client, versionOpt || b.version)

  // 旧连接的迟到事件一律丢弃
  const alive = () => s.bot === b

  // ── 生命周期 ──
  // 「进入游戏」用多个信号兜底：不同服务端触发的事件不一样，
  // 有的不发 update_health（spawn 不来），有的 login 事件异常。
  // 只要收到其中任何一个，就说明连接已可用。
  let playingEmitted = false
  const markPlaying = (reason) => {
    if (playingEmitted || !alive()) return
    playingEmitted = true
    s.connecting = false
    logAt('info', 'event', `playing (${reason}) version=${b.version}`)
    emitS(s, { ev: 'state', value: 'playing' })
    emitS(s, { ev: 'log', level: 'info', text: `已进入游戏（${reason}），实际版本 ${b.version}` })
    emitS(s, { ev: 'version', value: b.version })
    pushPlayers(s)
  }

  b.once('login', () => {
    logAt('info', 'event', 'login')
    markPlaying('login 事件')
  })
  b.once('spawn', () => {
    logAt('info', 'event', 'spawn', { position: b.entity?.position })
    markPlaying('spawn 事件')
  })
  if (b._client) b._client.once('login', () => markPlaying('登录包'))
  b.once('message', () => markPlaying('首条消息'))

  b.once('spawn', () => {
    if (!alive()) return
    s.connecting = false
    emitS(s, { ev: 'state', value: 'playing' })
    const p = b.entity?.position
    if (p) {
      emitS(s, { ev: 'position', x: p.x, y: p.y, z: p.z, yaw: b.entity.yaw, pitch: b.entity.pitch })
    }
    pushPlayers(s)
  })

  // ── 消息 ──
  b.on('message', (jsonMsg, position, sender, verified) => {
    if (!alive()) return
    const msg = serializeMessage(jsonMsg, position, sender)
    logAt('debug', 'msg', `${position || 'chat'} from=${sender || '-'}`, {
      plain: msg.plain,
      type: msg.type,
      verified: !!verified,
      json: msg.json
    })
    emitS(s, { ev: 'message', ...msg, verified: !!verified })
  })

  // ── 玩家列表（节流）──
  // 服务端在玩家进出、延迟变化时会频繁触发这些事件。如果每次都推送全量列表，
  // JSON 序列化与管道写入会阻塞 Node 事件循环；而 mineflayer 的物理循环带时间
  // 补偿，阻塞后会集中补 tick，导致单秒内发出远超正常数量的移动包，被反作弊
  // 判定为异常。这里限制为最多每秒推送一次。
  let playersTimer = null
  let playersPending = false
  const schedulePushPlayers = () => {
    if (!alive()) return
    if (playersTimer) {
      playersPending = true
      return
    }
    pushPlayers(s)
    playersTimer = trackTimer(s, setTimeout(() => {
      playersTimer = null
      if (playersPending) {
        playersPending = false
        schedulePushPlayers()
      }
    }, 1000))
  }

  b.on('playerJoined', () => schedulePushPlayers())
  b.on('playerLeft', () => schedulePushPlayers())

  // ── 血量 / 饥饿 ──
  b.on('health', () => {
    if (!alive()) return
    emitS(s, {
      ev: 'health',
      health: b.health ?? 0,
      food: b.food ?? 0,
      saturation: b.foodSaturation ?? 0
    })
  })

  // ── 位置：定时上报（避免每 tick 刷屏）──
  b.on('physicsTick', () => {
    if (!alive()) return
    const now = Date.now()
    if (now - s.lastPosSent < 500) return
    s.lastPosSent = now
    const p = b.entity?.position
    if (!p) return
    emitS(s, {
      ev: 'position',
      x: Number(p.x.toFixed(2)),
      y: Number(p.y.toFixed(2)),
      z: Number(p.z.toFixed(2)),
      yaw: Number((b.entity.yaw ?? 0).toFixed(3)),
      pitch: Number((b.entity.pitch ?? 0).toFixed(3))
    })
  })

  // ── 服务器状态（每秒推送）──
  // TPS 估算：服务端周期性下发 update_time，worldAge 每个游戏 tick 递增 1。
  // 用两次采样的 worldAge 差值除以真实时间差，得到实际 tick 速率。
  let lastWorldAge = null
  let lastWorldAgeMs = 0
  let tpsEstimate = -1
  if (b._client) {
    b._client.on('update_time', (packet) => {
      if (!packet || packet.worldAge == null) return
      const now = Date.now()
      if (lastWorldAge != null && lastWorldAgeMs > 0) {
        const dAge = packet.worldAge - lastWorldAge
        const dSec = (now - lastWorldAgeMs) / 1000
        if (dAge > 0 && dSec > 0.1) {
          const tps = dAge / dSec
          if (tps > 0 && tps < 45) {
            tpsEstimate = (tpsEstimate < 0) ? tps : (tpsEstimate * 0.7 + tps * 0.3)
          }
        }
      }
      lastWorldAge = packet.worldAge
      lastWorldAgeMs = now
    })
  }

  const statsTimer = trackTimer(s, setInterval(() => {
    if (!alive()) {
      return
    }
    if (!b.entity) return
    const gm = b.game?.gameMode
    const gmName = gm == null ? '' : String(gm)
    emitS(s, {
      ev: 'stats',
      gamemode: gmName,
      dimension: b.game?.dimension ?? '',
      level: b.experience?.level ?? 0,
      points: b.experience?.points ?? 0,
      progress: b.experience?.progress ?? 0,
      health: b.health,
      food: b.food,
      tps: tpsEstimate,
      mspt: tpsEstimate > 0 ? 1000 / tpsEstimate : -1,
      brand: b.game?.serverBrand ?? ''
    })
  }, 1000))

  // ── 接管移动包发送 ──
  // mineflayer 的 updatePosition 每 tick 都会因浮点误差重发 look/position_look：
  // lastSentYaw 以微小增量逼近目标值，但永远追不上，导致 lookUpdated 恒为真。
  // 同时 onGround 在物理模拟下反复翻转。这两点会被 Grim 的 TickTimer 判定为异常。
  // 这里关闭物理模拟并接管移动包，改由我们按固定 20Hz 发送内容恒定的包。
  b.physicsEnabled = false

  const MOVE_PACKETS = new Set(['flying', 'position', 'look', 'position_look'])
  const moveWrite = b._client.write.bind(b._client)
  b._client.write = (name, params) => {
    if (MOVE_PACKETS.has(name)) return true // 丢弃 mineflayer 自己发的
    return moveWrite(name, params)
  }

  // 1.21.2+ 的客户端每个 tick 必须发 tick_end 包，
  // 否则 Grim 的 TickTimer 会判定为「未发送 tick 结束」并持续累加违规。
  // mineflayer 作为纯聊天 bot 从未发过这个包，这正是 TickTimer (x480) 的直接原因。
  const hasTickEnd = (() => {
    try {
      const data = mcDataLoader(b.version)
      const types = data.protocol.play.toServer.types
      const pk = types.packet_serverbound || types.packet
      const names = Object.values(pk[1][0].type[1].mappings ?? {})
      return names.includes('tick_end')
    } catch {
      return false
    }
  })()
  log('tick_end supported:', hasTickEnd, 'version:', b.version)

  let moveTick = 0
  let moveSent = 0
  // Windows 的系统定时器分辨率约 15.6ms，直接 setInterval(50) 实际会变成 ~62ms，
  // 导致每秒只发 16 个 tick。这里改成高频检查 + 时间补偿，让间隔贴近 50ms。
  let nextAt = performance.now() + 50
  const tickTimer = trackTimer(s, setInterval(() => {
    if (!alive()) {
      return
    }
    const ent = b.entity
    if (!ent || !ent.position || !Number.isFinite(ent.position.x)) return

    const now = performance.now()
    if (now < nextAt - 6) return // 还没到点

    moveTick++
    const onGround = ent.onGround !== false
    try {
      // 每秒补一次完整位置，其余 tick 只报 onGround，节奏与原版一致
      if (moveTick % 20 === 0) {
        moveWrite('position', {
          x: ent.position.x,
          y: ent.position.y,
          z: ent.position.z,
          onGround,
          flags: { onGround }
        })
      } else {
        moveWrite('flying', { onGround, flags: { onGround } })
      }
      // 1.21.2+：每个 tick 结束发 tick_end，Grim 靠它确认 tick 完整
      if (hasTickEnd) moveWrite('tick_end', {})
      ++moveSent
    } catch {
      /* 连接已断开 */
    }

    nextAt += 50
    if (now - nextAt > 200) nextAt = now + 50 // 落后太多就重置，避免雪崩式补发
  }, 16))

  trackTimer(s, setInterval(() => {
    if (!alive()) return
    if (moveSent > 0) logAt('debug', 'move', `约 ${Math.round(moveSent / 10)} 包/秒`)
    moveSent = 0
  }, 10000))

  // ── 无法处理的服务端交互包：捕获并做出合理响应，避免崩溃 ──
  // 容器界面、对话窗等交互我们不做完整实现，收到后立刻关闭，
  // 等价于玩家按了 Esc，服务端不会因为「客户端没响应」而卡住。
  if (b._client) {
    b._client.on('error', (e) => {
      if (!alive()) return
      const msg = e?.message ?? String(e)
      log('client error:', msg)
      // 解析错位会让这条连接彻底废掉（之后发什么都无效，最后 30 秒超时）。
      // 与其让用户对着一个「看着在游戏里但没反应」的界面，不如立刻断开并说明原因。
      if (/Parse error|abnormally large|timed out/i.test(msg)) {
        emitS(s, {
          ev: 'error',
          message: `协议解析失败，连接已不可用并断开：${msg.slice(0, 120)}`
        })
        emitS(s, { ev: 'state', value: 'disconnected' })
        s.bot = null
        clearTimers(s)
        try {
          b.quit('parse error')
        } catch {
          /* ignore */
        }
        return
      }
      emitS(s, { ev: 'log', level: 'warn', text: `协议异常已忽略：${msg}` })
    })

    b._client.on('open_window', (packet) => {
      log('open_window ignored, closing windowId=', packet?.windowId)
      try {
        b._client.write('close_window', { windowId: packet?.windowId ?? 0 })
      } catch {
        /* ignore */
      }
    })

    b._client.on('open_screen', (packet) => {
      log('open_screen ignored:', packet?.windowId)
      try {
        b._client.write('close_window', { windowId: packet?.windowId ?? 0 })
      } catch {
        /* ignore */
      }
    })

    // 1.21.6+ 的对话窗，直接拒绝
    b._client.on('show_dialog', () => {
      log('show_dialog ignored')
      try {
        b._client.write('custom_payload', {
          channel: 'minecraft:dialog_response',
          data: Buffer.alloc(0)
        })
      } catch {
        /* ignore */
      }
    })

    // 任何解析失败都记录但不中断
    b._client.on('packet', (data, meta) => {
      if (!meta || !meta.name) {
        logAt('debug', 'packet', 'unparsed packet dropped')
      }
    })
  }

  // ── 被踢 ──
  b.on('kicked', (reason) => {
    s.connecting = false // 连接阶段被踢时也要清，否则下次 connect 会报「已经存在连接」
    if (!alive()) return
    logAt('warn', 'event', 'kicked', { reason })
    emitS(s, { ev: 'kicked', reason: chatToPlain(reason, b.version) })
    emitS(s, { ev: 'state', value: 'disconnected' })
    s.bot = null
    clearTimers(s)
  })

  // ── 错误 ──
  b.on('error', (err) => {
    if (!alive()) return
    logAt('error', 'event', 'bot error', { message: err?.message, stack: err?.stack })
    emitS(s, { ev: 'error', message: err?.message ?? String(err) })
    // 连接阶段的错误不会再触发 end 事件，这里兜底清理
    if (s.connecting) {
      s.connecting = false
      s.bot = null
      clearTimers(s)
      emitS(s, { ev: 'state', value: 'disconnected' })
    }
  })

  // ── 断开 ──
  b.on('end', (reason) => {
    s.connecting = false
    const wasCurrent = s.bot === b
    logAt('warn', 'event', 'end', { reason, wasCurrent })
    if (wasCurrent) s.bot = null
    clearTimers(s)
    if (!wasCurrent) return
    emitS(s, { ev: 'log', level: 'info', text: `连接结束: ${reason ?? 'unknown'}` })
    emitS(s, { ev: 'state', value: 'disconnected' })
  })

  // ── TAB 补全响应 ──
  b._client.on('tab_complete', (packet) => {
    if (!alive()) return
    const id = packet.transactionId ?? s.tabTxId
    const waiter = s.pendingTabs.get('*') ?? s.pendingTabs.get(id)
    const payload = {
      ev: 'tabcomplete',
      id,
      start: packet.start ?? 0,
      length: packet.length ?? 0,
      matches: (packet.matches ?? []).map((m) => {
        if (typeof m === 'string') return { match: m, tooltip: null }
        return { match: m.match ?? '', tooltip: m.tooltip ? String(m.tooltip) : null }
      })
    }
    logAt('debug', 'tab', 'response', {
      id: payload.id,
      start: payload.start,
      length: payload.length,
      count: payload.matches.length,
      first: payload.matches.slice(0, 5).map((m) => m.match)
    })
    if (waiter) {
      s.pendingTabs.delete('*')
      s.pendingTabs.delete(id)
      waiter(payload)
    } else {
      emitS(s, payload)
    }
  })
}

// ─────────────────────────── 命令分发 ───────────────────────────

// 统一发送聊天/指令：优先用 NMP 的签名通道，避免依赖 mineflayer 的 chat 包装
// （client.chat 要等 playerJoin 包到达后才赋值，1.21+ 上有时会晚到甚至缺失）
function sendChatText(bot, t) {
  const c = bot._client
  const signed = !!(c.profileKeys && c._session)
  const channel = signed ? 'signed' : 'unsigned'
  logAt('info', 'send', `chat channel: ${channel}`, {
    kind: t.startsWith('/') ? 'command' : 'chat',
    text: t,
    signed,
    hasProfileKeys: !!c.profileKeys,
    hasSession: !!c._session
  })
  if (typeof c._signedChat === 'function') {
    c._signedChat(t, {})
    return
  }
  if (typeof c.chat === 'function') {
    c.chat(t)
    return
  }
  // 老协议兜底
  c.write('chat', { message: t })
}

function handleChat(cmd) {
  const s = sessionOf(cmd.session)
  if (!s.bot) {
    emitS(s, { ev: 'error', message: '未连接' })
    return
  }
  const t = String(cmd.text ?? '')
  if (!t) return
  logAt('debug', 'send', 'handleChat', { session: s.id, text: t })
  try {
    sendChatText(s.bot, t)
    logAt('debug', 'send', 'ok')
  } catch (e) {
    logAt('error', 'send', 'failed', { message: e.message, stack: e.stack, text: t })
    emitS(s, { ev: 'error', message: `发送失败: ${e.message}` })
  }
}

/**
 * TAB 补全：直接发底层包，因为 mineflayer 的 tabComplete() 会把
 * start / length 丢掉（多参数命令必须靠这两个字段才能正确替换）。
 */
function handleTabComplete(cmd) {
  const s = sessionOf(cmd.session)
  const bot = s.bot
  if (!bot || !bot._client) {
    emitS(s, { ev: 'error', message: '未连接' })
    return
  }
  const text = String(cmd.text ?? '')
  const id = Number(cmd.id ?? s.tabTxId++)
  logAt('info', 'tab', 'request', { session: s.id, id, text })

  let timedOut = false
  const timer = setTimeout(() => {
    if (timedOut) return
    timedOut = true
    s.pendingTabs.delete('*')
    emitS(s, { ev: 'tabcomplete', id, start: 0, length: 0, matches: [], timeout: true })
  }, 3500)
  trackTimer(s, timer)

  s.pendingTabs.set('*', (payload) => {
    clearTimeout(timer)
    emitS(s, { ...payload, id })
  })

  // 版本差异：
  //   1.21.2+ : { transactionId, text }
  //   旧版    : { text, assumeCommand?, lookedAtBlock? }
  // 多余字段会被 protodef 忽略，缺失的必需字段会报错，所以一次性全填。
  const packet = {
    text,
    transactionId: id,
    assumeCommand: false,
    lookedAtBlock: toBlockPos(bot.entity?.position)
  }

  try {
    bot._client.write('tab_complete', packet)
  } catch (e) {
    clearTimeout(timer)
    s.pendingTabs.delete('*')
    emitS(s, { ev: 'tabcomplete', id, start: 0, length: 0, matches: [], error: e.message })
  }
}

function handleControl(cmd) {
  const s = sessionOf(cmd.session)
  if (!s.bot) return
  try {
    s.bot.setControlState(cmd.key, !!cmd.state)
  } catch (e) {
    emitS(s, { ev: 'error', message: `控制失败: ${e.message}` })
  }
}

function handleLook(cmd) {
  const s = sessionOf(cmd.session)
  if (!s.bot) return
  try {
    s.bot.look(Number(cmd.yaw) || 0, Number(cmd.pitch) || 0, true)
  } catch (e) {
    emitS(s, { ev: 'error', message: `转向失败: ${e.message}` })
  }
}

/**
 * 正版登录（不连服务器）：走微软 device code，成功后回玩家名与 UUID。
 * 前端在「添加正版账户」时调用，登录结果写回配置。
 */
async function handleLogin(cmd) {
  const s = sessionOf(cmd.session)
  const account = String(cmd.account ?? '').trim()
  if (!account) {
    emitS(s, { ev: 'login', ok: false, account, error: '缺少账户标识' })
    return
  }
  if (!activeClientId) {
    emitS(s, { ev: 'login', ok: false, account,
      error: '未配置微软 Client ID：请设置环境变量 MISTCRAFT_CLIENT_ID，或在本地 config.json 中填写 msaClientId' })
    return
  }
  const cacheName = account.replace(/[^a-zA-Z0-9._@-]/g, '_')
  const profilesFolder = path.join(
    process.env.APPDATA || process.cwd(), 'Mistcraft', 'msa-cache', cacheName
  )
  emitS(s, { ev: 'login', ok: null, stage: 'start', account })

  const onCode = (data) => {
    const code = normalizeDeviceCode(data)
    emitS(s, {
      ev: 'msa_code',
      userCode: code.userCode,
      url: code.url,
      expiresIn: code.expiresIn,
      message: code.message
    })
  }

  const attempt = async (clientId) => {
    const flow = new Authflow(
      account,
      profilesFolder,
      { authTitle: clientId, deviceType: 'Nintendo', flow: flowFor(clientId) },
      onCode
    )
    return await flow.getMinecraftJavaToken({ fetchProfile: true, fetchCertificates: false })
  }

  try {
    let res
    try {
      res = await attempt(activeClientId)
    } catch (e) {
      const msg = String(e?.message ?? e)
      // 主 Client ID 被拒时，如果配置了后备 ID 再试一次
      if (FALLBACK_CLIENT_ID && activeClientId !== FALLBACK_CLIENT_ID) {
        emitS(s, {
          ev: 'log', level: 'warn',
          text: `主 Client ID 登录失败（${msg}），改用后备 ID 重试`
        })
        activeClientId = FALLBACK_CLIENT_ID
        res = await attempt(activeClientId)
      } else {
        throw e
      }
    }
    const profile = res?.profile
    if (!profile || profile.error) {
      emitS(s, {
        ev: 'login', ok: false, account,
        error: '这个微软账户没有 Minecraft Java 版'
      })
      return
    }
    emitS(s, { ev: 'login', ok: true, account, name: profile.name, uuid: profile.id })
  } catch (e) {
    emitS(s, { ev: 'login', ok: false, account, error: e?.message ?? String(e) })
  }
}

const handlers = {
  connect,
  chat: (c) => handleChat(c),
  command: (c) => handleChat({ ...c, text: '/' + String(c.text ?? '').replace(/^\//, '') }),
  tabcomplete: handleTabComplete,
  disconnect: (c) => disconnect(sessionOf(c.session)),
  control: handleControl,
  look: handleLook,
  players: (c) => pushPlayers(sessionOf(c.session)),
  login: handleLogin,
  // 主动查询一次服务器信息（不登录）
  ping: (c) => {
    const started = Date.now()
    const echo = { session: c.session ?? DEFAULT_SESSION, key: c.key ?? null }
    logAt('info', 'ping', `${c.host}:${c.port ?? 25565}`, { key: c.key, version: c.version })
    import('minecraft-protocol').then((nmp) => {
      const proto = nmp.default ?? nmp
      proto.ping({
        host: c.host,
        port: Number(c.port ?? 25565),
        version: c.version && c.version !== 'auto' ? String(c.version) : undefined
      }, (err, res) => {
        if (err) {
          logAt('warn', 'ping', 'failed', { host: c.host, error: err.message })
          emit({ ev: 'pong', ok: false, error: err.message, ...echo, latency: -1 })
          return
        }
        logAt('debug', 'ping', 'ok', { host: c.host, latency: Date.now() - started, res })
        emit({ ev: 'pong', ok: true, data: res, ...echo, latency: Date.now() - started })
      })
    }).catch((e) => {
      logAt('error', 'ping', 'exception', { message: e.message })
      emit({ ev: 'pong', ok: false, error: e.message, ...echo, latency: -1 })
    })
  },
  quit: () => {
    for (const s of sessions.values()) disconnect(s, true)
    emit({ ev: 'bye' })
    setTimeout(() => process.exit(0), 50)
  }
}

// ─────────────────────────── 主循环 ───────────────────────────

const rl = createInterface({ input: process.stdin, crlfDelay: Infinity })

rl.on('line', (line) => {
  const s = line.trim()
  if (!s) return
  let msg
  try {
    msg = JSON.parse(s)
  } catch {
    log('bad json:', s.slice(0, 200))
    return
  }
  const cmd = msg.cmd
  const h = handlers[cmd]
  if (!h) {
    emit({ ev: 'error', message: `未知命令: ${cmd}`, session: msg.session ?? DEFAULT_SESSION })
    return
  }
  try {
    const r = h(msg)
    // login 是异步的，异常在它内部处理
    if (r && typeof r.catch === 'function') {
      r.catch((e) => emit({ ev: 'error', message: `命令 ${cmd} 执行失败: ${e.message}` }))
    }
  } catch (e) {
    emit({ ev: 'error', message: `命令 ${cmd} 执行失败: ${e.message}` })
  }
})

rl.on('close', () => {
  // 前端退出，连带清理
  for (const s of sessions.values()) disconnect(s, true)
  setTimeout(() => process.exit(0), 100)
})

process.on('uncaughtException', (e) => {
  emit({ ev: 'error', message: `未捕获异常: ${e?.message ?? e}` })
  try {
    log(e?.stack ?? '')
  } catch {
    /* ignore */
  }
})
process.on('unhandledRejection', (e) => {
  emit({ ev: 'error', message: `未处理的 Promise 拒绝: ${e?.message ?? e}` })
})

// 列出后端支持的正式版本（1.17 及以上），供前端做版本选择
function listSupportedVersions() {
  try {
    const all = mcDataLoader.supportedVersions?.pc || []
    return all
      .filter((v) => /^\d+\.\d+(\.\d+)?$/.test(v)) // 排除快照与预发布
      .filter((v) => {
        const m = /^(\d+)\.(\d+)/.exec(v)
        if (!m) return false
        const major = Number(m[1])
        const minor = Number(m[2])
        if (major >= 26) return true // 26.x 新版本号体系
        return major === 1 && minor >= 17
      })
  } catch {
    return []
  }
}

// 启动握手：告诉前端后端就绪，并报告可用的库版本
logAt('info', 'init', 'bridge starting', {
  node: process.version,
  platform: process.platform,
  arch: process.arch,
  cwd: process.cwd(),
  appdata: process.env.APPDATA,
  clientIdConfigured: Boolean(CLIENT_ID),
  flow: flowFor(CLIENT_ID),
  fallbackConfigured: Boolean(FALLBACK_CLIENT_ID),
  logLevel: LOG_LEVEL,
  envLogLevel: process.env.MISTCRAFT_LOG || '(unset)'
})
emit({
  ev: 'ready',
  node: process.version,
  versions: listSupportedVersions(),
  capabilities: [
    'connect', 'chat', 'command', 'tabcomplete', 'control', 'look',
    'players', 'ping', 'login', 'multisession'
  ]
})
logAt('info', 'init', 'bridge ready')
process.stdin.on('end', () => logAt('info', 'init', 'stdin ended'))
process.stdin.on('error', (e) => logAt('error', 'init', 'stdin error', { message: e.message }))
