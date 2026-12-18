// 临时验证：bridge 能同时维持多个 session（前台 + 后台连接）
import { spawn } from 'child_process'

const bridge = spawn(process.execPath, ['bridge.js'], {
  cwd: process.cwd(),
  stdio: ['pipe', 'pipe', 'pipe']
})

const states = new Map() // session -> 最后状态
let ready = false
let failures = 0

bridge.stdout.on('data', (d) => {
  for (const line of d.toString().split('\n')) {
    if (!line.trim()) continue
    let msg
    try {
      msg = JSON.parse(line)
    } catch {
      continue
    }
    if (msg.ev === 'ready') {
      ready = true
      console.log('ready, versions:', (msg.versions || []).length)
      start()
    }
    if (msg.ev === 'state') {
      states.set(msg.session, msg.value)
      console.log(`state[${msg.session}] = ${msg.value}`)
    }
    if (msg.ev === 'players') {
      console.log(`players[${msg.session}] = ${msg.list.length}`)
    }
    if (msg.ev === 'error') {
      console.log(`error[${msg.session}] ${msg.message}`)
      failures++
    }
    if (msg.ev === 'log' && msg.level === 'warn') {
      console.log(`warn[${msg.session}] ${msg.text}`)
    }
  }
})

bridge.stderr.on('data', () => {})

function send(obj) {
  bridge.stdin.write(JSON.stringify(obj) + '\n')
}

function start() {
  const common = { host: '127.0.0.1', port: 25566, version: '1.21.4', auth: 'offline' }
  send({ cmd: 'connect', session: 'a', username: 'Alpha', ...common })
  send({ cmd: 'connect', session: 'b', username: 'Beta', ...common })
}

setTimeout(() => {
  const a = states.get('a')
  const b = states.get('b')
  console.log('---')
  console.log('a =', a, ' b =', b)
  const ok = a === 'playing' && b === 'playing'
  console.log(ok ? 'RESULT: PASS (两个连接同时在线)' : 'RESULT: FAIL')
  send({ cmd: 'quit' })
  setTimeout(() => process.exit(ok ? 0 : 1), 400)
}, 12000)
