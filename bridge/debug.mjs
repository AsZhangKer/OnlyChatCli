// 复现并打印完整堆栈
import mineflayer from 'mineflayer'

const version = process.argv[2] || '1.21.4'
const bot = mineflayer.createBot({
  host: '127.0.0.1',
  port: 25566,
  username: 'DebugBot',
  auth: 'offline',
  version
})

bot.on('login', () => console.log('LOGIN OK', bot.version))
bot.on('spawn', () => {
  console.log('SPAWN OK at', bot.entity.position)
  setTimeout(() => { bot.quit(); process.exit(0) }, 2500)
})
bot.on('error', (e) => { console.log('ERROR:', e.stack || e.message) })
bot.on('kicked', (r) => console.log('KICKED:', JSON.stringify(r)))
bot.on('end', (r) => { console.log('END:', r); setTimeout(() => process.exit(1), 200) })
setTimeout(() => { console.log('TIMEOUT'); process.exit(2) }, 25000)
