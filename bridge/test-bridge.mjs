// 临时测试脚本：驱动 bridge.js 做一次 ping 和一次连接尝试
import { spawn } from 'child_process'

const host = process.argv[2] || 'mc.hypixel.net'
const port = Number(process.argv[3] || 25565)
const user = process.argv[4] || 'MistcraftTest'
const version = process.argv[5] || 'auto'

const p = spawn('node', ['bridge.js'], { stdio: ['pipe', 'pipe', 'pipe'] })

p.stdout.on('data', (d) => {
  for (const line of d.toString().split('\n')) {
    if (!line.trim()) continue
    try {
      const j = JSON.parse(line)
      // 简化输出，避免刷屏
      if (j.ev === 'position') continue
      if (j.ev === 'message') {
        console.log(`[${j.type}] ${j.plain}`)
      } else {
        console.log(JSON.stringify(j))
      }
    } catch {
      console.log('RAW:', line)
    }
  }
})
p.stderr.on('data', (d) => process.stderr.write('[err] ' + d))

const send = (o) => p.stdin.write(JSON.stringify(o) + '\n')

send({ cmd: 'ping', host, port, version })

setTimeout(() => {
  console.log('--- 尝试连接 ---')
  send({ cmd: 'connect', host, port, username: user, version, auth: 'offline' })
}, 3000)

setTimeout(() => {
  console.log('--- 发送一条聊天 ---')
  send({ cmd: 'chat', text: 'hello from mistcraft' })
}, 12000)

setTimeout(() => {
  console.log('--- 请求补全 ---')
  send({ cmd: 'tabcomplete', id: 7, text: '/gi' })
}, 15000)

setTimeout(() => {
  console.log('--- 退出 ---')
  send({ cmd: 'quit' })
  setTimeout(() => process.exit(0), 800)
}, 20000)
