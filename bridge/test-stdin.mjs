// 对照实验：验证 stdin 管道读取是否正常
process.stdin.setEncoding('utf8')
process.stderr.write('STDIN_TEST_READY\n')

process.stdin.on('data', (d) => {
  process.stderr.write('GOT: ' + JSON.stringify(d) + '\n')
})
process.stdin.on('end', () => {
  process.stderr.write('STDIN_ENDED\n')
  process.exit(0)
})
process.stdin.on('error', (e) => {
  process.stderr.write('STDIN_ERROR: ' + e.message + '\n')
})

setTimeout(() => {
  process.stderr.write('TIMEOUT_EXIT\n')
  process.exit(0)
}, 8000)
