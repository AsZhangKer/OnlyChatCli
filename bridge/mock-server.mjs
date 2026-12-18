// 本地测试服务器（离线模式）
// 用 node-minecraft-protocol 自带的 server 实现，方便在无 Java 环境验证客户端
import nmp from 'minecraft-protocol'
import nbt from 'prismarine-nbt'

const version = process.argv[2] || '1.21.4'
const port = Number(process.argv[3] || 25566)

const server = nmp.createServer({
  'online-mode': false,
  port,
  version,
  motd: 'Mistcraft Test Server',
  maxPlayers: 20,
  // 关掉压缩更省事，也更容易看清原始包
  compressionThreshold: 256
})

// 判断是否为 1.20.3+（聊天组件改用 NBT 编码）
const isNbtChat = (() => {
  const m = /^1\.(\d+)(?:\.(\d+))?/.exec(version)
  if (!m) return true
  const minor = Number(m[1])
  const patch = Number(m[2] ?? 0)
  if (minor > 20) return true
  if (minor === 20) return patch >= 3
  return false
})()

// 1.19.3 起 player_info 的 action 改为位掩码
const isBitfieldPlayerInfo = (() => {
  const m = /^1\.(\d+)(?:\.(\d+))?/.exec(version)
  if (!m) return true
  const minor = Number(m[1])
  const patch = Number(m[2] ?? 0)
  if (minor > 19) return true
  if (minor === 19) return patch >= 3
  return false
})()

function fakeUuid(seed) {
  const hex = (seed * 0x9e3779b1 >>> 0).toString(16).padStart(8, '0')
  return `${hex}-1111-2222-3333-${hex}abcd`.slice(0, 36)
}

function sendPlayerList(client) {
  const names = ['Steve', 'Alex', 'Notch']
  const data = names.map((n, i) => {
    const base = { uuid: fakeUuid(i + 1) }
    if (isBitfieldPlayerInfo) {
      base.player = { name: n, properties: [] }
      base.gamemode = i === 2 ? 1 : 0
      base.latency = 20 + i * 37
    } else {
      base.name = n
      base.properties = []
      base.gamemode = i === 2 ? 1 : 0
      base.ping = 20 + i * 37
    }
    return base
  })

  try {
    if (isBitfieldPlayerInfo) {
      client.write('player_info', {
        action: {
          add_player: true,
          initialize_chat: false,
          update_game_mode: true,
          update_listed: true,
          update_latency: true,
          update_display_name: false,
          update_hat: false,
          update_list_order: false
        },
        data
      })
    } else {
      // 老版本：每种 action 单独发一次
      client.write('player_info', { action: 'add_player', data })
      client.write('player_info', { action: 'update_game_mode', data })
      client.write('player_info', { action: 'update_latency', data })
    }
  } catch (e) {
    console.log('[player_info] write failed:', e.message)
  }
}

function nbtText(s, color) {
  const value = { text: nbt.string(s) }
  if (color) value.color = nbt.string(color)
  return nbt.comp(value)
}

function sysChat(client, text, actionBar = false) {
  const content = isNbtChat ? nbtText(text) : JSON.stringify({ text })
  try {
    client.write('system_chat', { content, isActionBar: actionBar })
  } catch (e) {
    console.log('write system_chat failed:', e.message)
  }
}

server.on('playerJoin', (client) => {
  console.log(`[join] ${client.username} (version=${client.version})`)
  sysChat(client, `欢迎 ${client.username} 来到 Mistcraft 测试服`)
  sysChat(client, '这是一个离线模式服务器，用于验证客户端功能')

  // 直接监听底层包名，不同版本的聊天包名不一样
  // 1.19+ : chat_message / chat_command
  // 1.19 前: chat
  client.on('chat_message', (p) => {
    const msg = typeof p.message === 'string' ? p.message : JSON.stringify(p)
    console.log(`[chat] ${client.username}: ${msg}`)
    sysChat(client, `${client.username} 说：${msg}`)
  })
  client.on('chat_command', (p) => {
    console.log(`[command] ${client.username}: /${p.command}`)
    sysChat(client, `${client.username} 执行命令：/${p.command}`)
  })
  client.on('chat_command_signed', (p) => {
    console.log(`[command] ${client.username}: /${p.command} (signed)`)
    sysChat(client, `${client.username} 执行命令：/${p.command}`)
  })
  client.on('chat', (p) => {
    // 老版本（1.19 之前）
    const msg = typeof p.message === 'string' ? p.message : JSON.stringify(p)
    console.log(`[chat-legacy] ${client.username}: ${msg}`)
    sysChat(client, `${client.username} 说：${msg}`)
  })

  // TAB 补全：服务端要挂在 client 上才收得到这个包
  client.on('tab_complete', (p) => onTab(client, p))
  client.on('tabComplete', (p) => onTab(client, p))

  // 发一条带颜色的 action bar
  setTimeout(() => {
    const content = isNbtChat
      ? nbtText('这是 action bar', 'aqua')
      : JSON.stringify({ text: '这是 action bar', color: 'aqua' })
    try {
      client.write('system_chat', { content, isActionBar: true })
    } catch { /* 版本不支持就跳过 */ }
  }, 1500)

  // 玩家列表：让客户端侧栏有内容可点
  setTimeout(() => sendPlayerList(client), 800)

  // 隔一会推一条系统消息，验证接收
  let n = 0
  const timer = setInterval(() => {
    n++
    sysChat(client, `服务器定时消息 #${n}`)
    if (n >= 3) clearInterval(timer)
  }, 4000)
})

// 客户端发来的聊天
server.on('chat', (client, packet) => {
  const msg = typeof packet.message === 'string' ? packet.message : JSON.stringify(packet)
  console.log(`[chat] ${client.username}: ${msg}`)
  sysChat(client, `${client.username} 说：${msg}`)
})

server.on('playerLeave', (client) => {
  console.log(`[leave] ${client.username}`)
})

// 处理 tab 补全请求（NMP 把 server 端的事件暴露为 tab_complete 或 tabComplete）
function onTab(client, packet) {
  const text = String(packet.text || '')
  const start = text.lastIndexOf(' ') + 1
  let prefix = text.slice(start)
  let pool = ['Steve', 'Alex']
  if (text.startsWith('/gamemode')) {
    pool = ['creative', 'adventure', 'survival', 'spectator']
  } else if (text.startsWith('/')) {
    pool = ['help', 'list', 'gamemode', 'tp', 'spawn', 'time']
  }
  // "/" 本身不算前缀，命令名要从斜杠后面开始比
  if (text.startsWith('/') && prefix === '/') prefix = ''

  let matches = pool.filter((w) => w.startsWith(prefix)).map((w) => ({ match: w, tooltip: null }))

  // 故意模拟「会想把斜杠一起替换掉」的服务端：text 只有 "/" 时给出
  // start=0 / length=1。客户端必须自己保护住这个斜杠。
  let outStart = start
  let outLength = prefix.length
  if (text === '/') {
    outStart = 0
    outLength = 1
  }

  console.log(`[tab] ${client.username} "${text}" -> ${matches.length}`)
  try {
    client.write('tab_complete', {
      transactionId: packet.transactionId ?? 1,
      start: outStart,
      length: outLength,
      matches
    })
  } catch (e) {
    console.log('tab_complete write failed:', e.message)
  }
}
server.on('error', (e) => console.log('[server error]', e.message))
server.on('listening', () => {
  console.log(`[ready] 测试服已启动 ${version} @ 127.0.0.1:${port} (offline-mode)`)
})

process.on('SIGINT', () => {
  server.close()
  process.exit(0)
})
