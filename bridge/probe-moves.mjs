// 本地验证：连接 mock server，统计实际发出的移动包类型与频率
import mineflayer from 'mineflayer'

const HOST = process.env.MOCK_HOST || '127.0.0.1'
const PORT = Number(process.env.MOCK_PORT || 25566)
const VERSION = process.env.MOCK_VER || '1.21.4'

const bot = mineflayer.createBot({
  host: HOST, port: PORT, username: 'HookProbe', auth: 'offline', version: VERSION
})

const MOVE = new Set(['flying', 'position', 'look', 'position_look'])
const sent = []
const moveWrite = bot._client.write.bind(bot._client)
bot._client.write = (name, params) => {
  if (MOVE.has(name)) return true
  return moveWrite(name, params)
}

// 模拟 bridge 的定时器（高频检查 + 时间补偿，含 tick_end）
let tick = 0
let nextAt = performance.now() + 50
const timer = setInterval(() => {
  const now = performance.now()
  if (now < nextAt - 6) return
  tick++
  try {
    if (tick % 20 === 0) {
      moveWrite('position', { x: 0, y: 64, z: 0, onGround: true, flags: { onGround: true } })
    } else {
      moveWrite('flying', { onGround: true, flags: { onGround: true } })
    }
    moveWrite('tick_end', {})
    sent.push(Date.now())
  } catch (e) {
    console.log('[write fail]', e.message)
  }
  nextAt += 50
  if (now - nextAt > 200) nextAt = now + 50
}, 16)

bot.on('spawn', () => console.log('[SPAWN]', bot.entity.position))
bot.on('error', (e) => console.log('[ERR]', e.message))
bot.on('end', (r) => console.log('[END]', r))

setTimeout(() => {
  const now = Date.now()
  const lastSec = sent.filter((t) => now - t < 1000).length
  console.log('=== 结果 ===')
  console.log('总发包:', sent.length, '最近1秒:', lastSec, '（预期 20）')
  // 间隔统计
  const gaps = []
  for (let i = 1; i < sent.length; i++) gaps.push(sent[i] - sent[i - 1])
  if (gaps.length) {
    const avg = gaps.reduce((a, b) => a + b, 0) / gaps.length
    const min = Math.min(...gaps)
    const max = Math.max(...gaps)
    const over60 = gaps.filter((g) => g > 60).length
    console.log(`间隔: 平均 ${avg.toFixed(1)}ms 最小 ${min} 最大 ${max} 超过60ms ${over60}/${gaps.length}`)
    console.log('样本:', gaps.slice(0, 20).join(','))
  }
  clearInterval(timer)
  bot.quit()
  process.exit(0)
}, 8000)
