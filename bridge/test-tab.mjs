// 验证服务器是否响应 tab_complete 请求
import mineflayer from 'mineflayer'

const bot = mineflayer.createBot({
  host: 'example.com',
  port: 25565,
  username: 'TestBot',
  auth: 'offline',
  version: '1.21.4'
})

let done = false

bot.on('login', () => console.log('[login]'))
bot.on('spawn', () => {
  console.log('[spawn] 位置', bot.entity?.position)
  setTimeout(() => {
    console.log('[send] tab_complete text="/"')
    try {
      bot._client.write('tab_complete', { transactionId: 1, text: '/' })
    } catch (e) {
      console.log('[send failed]', e.message)
    }
  }, 3000)

  setTimeout(() => {
    console.log('[send] tab_complete text="/gi"')
    try {
      bot._client.write('tab_complete', { transactionId: 2, text: '/gi' })
    } catch (e) {
      console.log('[send failed]', e.message)
    }
  }, 6000)

  setTimeout(() => {
    if (!done) console.log('[result] 服务器没有响应 tab_complete')
    bot.quit()
    process.exit(0)
  }, 12000)
})

bot._client.on('tab_complete', (packet) => {
  done = true
  const matches = (packet.matches || []).map((m) => (typeof m === 'string' ? m : m.match))
  console.log('[response] id=', packet.transactionId, 'start=', packet.start,
              'length=', packet.length, 'matches=', JSON.stringify(matches.slice(0, 15)),
              'total=', matches.length)
})

bot.on('kicked', (r) => console.log('[kicked]', typeof r === 'string' ? r : JSON.stringify(r)))
bot.on('error', (e) => console.log('[error]', e.message))
bot.on('end', (r) => console.log('[end]', r))
