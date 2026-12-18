module mistcraft-bridge

go 1.27.4

require github.com/Tnze/go-mc v1.20.1

require github.com/google/uuid v1.3.0 // indirect

// 用本地 fork 的 go-mc：原版在解析服务器 registry 的 NBT 时开启严格模式，
// 遇到客户端库还不认识的字段（如 Paper/Purpur 的 damage_type）就直接断开连接。
// fork 里关掉了严格模式，未知字段安全跳过。改动只有 net/packet/types.go 一处。
replace github.com/Tnze/go-mc => ./third_party/go-mc
