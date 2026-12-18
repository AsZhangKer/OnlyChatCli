// 各版本协议的包号表。
//
// 自己实现协议之后，1.20.5+ 的握手/登录/配置阶段在各版本间结构一致，
// 差别主要就是包号（以及少量字段）。把包号抽成表，同一套流程代码就能
// 同时服务 1.21.11（774）和 26.3（777）。
package main

type protoTable struct {
	name    string
	version int32

	// 登录阶段（两个版本一致，留字段是为了以后加版本方便）
	lgCbDisconnect int32
	lgCbEncrypt    int32
	lgCbSuccess    int32
	lgCbCompress   int32
	lgCbCustomQ    int32
	lgCbCookie     int32
	lgSbStart      int32
	lgSbKey        int32
	lgSbAck        int32
	lgSbCookieResp int32

	// 配置阶段
	cfgCbDisconnect   int32
	cfgCbFinish       int32
	cfgCbKeepAlive    int32
	cfgCbPing         int32
	cfgCbKnownPacks   int32
	cfgCbConduct      int32
	cfgCbRegistryData int32
	cfgSbClientInfo   int32
	cfgSbFinish       int32
	cfgSbKeepAlive    int32
	cfgSbPong         int32
	cfgSbKnownPacks   int32
	cfgSbConduct      int32

	// 游戏阶段
	cbDisconnect    int32
	cbKeepAlive     int32
	cbLogin         int32
	cbSystemChat    int32
	cbPlayerChat    int32
	cbDisguisedChat int32
	cbSuggestions   int32
	cbPlayerRemove  int32 // player_info_remove
	cbPlayerUpdate  int32 // player_info_update（TAB 里的成员信息）
	sbChat          int32
	sbChatCommand   int32
	sbKeepAlive     int32
	sbSuggestion    int32
	sbClientInfo    int32
}

// table263 是 26.3（协议 777）的包号表，数字来自官方协议文档。
var table263 = protoTable{
	name:    "26.3",
	version: 777,

	lgCbDisconnect: 0x00,
	lgCbEncrypt:    0x01,
	lgCbSuccess:    0x02,
	lgCbCompress:   0x03,
	lgCbCustomQ:    0x04,
	lgCbCookie:     0x05,
	lgSbStart:      0x00,
	lgSbKey:        0x01,
	lgSbAck:        0x03,
	lgSbCookieResp: 0x04,

	cfgCbDisconnect:   0x02,
	cfgCbFinish:       0x03,
	cfgCbKeepAlive:    0x04,
	cfgCbPing:         0x05,
	cfgCbRegistryData: 0x07,
	cfgCbKnownPacks:   0x0F,
	cfgCbConduct:      0x14,
	cfgSbClientInfo:   0x00,
	cfgSbFinish:       0x03,
	cfgSbKeepAlive:    0x04,
	cfgSbPong:         0x05,
	cfgSbKnownPacks:   0x07,
	cfgSbConduct:      0x09,

	cbDisconnect:    0x20,
	cbKeepAlive:     0x2D,
	cbLogin:         0x32,
	cbSystemChat:    0x7C,
	cbPlayerChat:    0x42,
	cbDisguisedChat: 0x21,
	cbSuggestions:   0x0F,
	cbPlayerRemove:  0x46,
	cbPlayerUpdate:  0x47,
	sbChat:          0x09,
	sbChatCommand:   0x07,
	sbKeepAlive:     0x1C,
	sbSuggestion:    0x0F,
	sbClientInfo:    0x0E,
}

// table12111 是 1.21.11（协议 774）的包号表。
// 与 26.3 相比：配置阶段少了 post_effects（26.3 插在 id 10），
// 所以 select_known_packs / code_of_conduct 各往前挪 1；
// 游戏阶段的 keep_alive / login / system_chat 等也各差 1~5。
var table12111 = protoTable{
	name:    "1.21.11",
	version: 774,

	lgCbDisconnect: 0x00,
	lgCbEncrypt:    0x01,
	lgCbSuccess:    0x02,
	lgCbCompress:   0x03,
	lgCbCustomQ:    0x04,
	lgCbCookie:     0x05,
	lgSbStart:      0x00,
	lgSbKey:        0x01,
	lgSbAck:        0x03,
	lgSbCookieResp: 0x04,

	cfgCbDisconnect:   0x02,
	cfgCbFinish:       0x03,
	cfgCbKeepAlive:    0x04,
	cfgCbPing:         0x05,
	cfgCbRegistryData: 0x07,
	cfgCbKnownPacks:   0x0E,
	cfgCbConduct:      0x13,
	cfgSbClientInfo:   0x00,
	cfgSbFinish:       0x03,
	cfgSbKeepAlive:    0x04,
	cfgSbPong:         0x05,
	cfgSbKnownPacks:   0x07,
	cfgSbConduct:      0x09,

	cbDisconnect:    0x20,
	cbKeepAlive:     0x2B,
	cbLogin:         0x30,
	cbSystemChat:    0x77,
	cbPlayerChat:    0x3D,
	cbDisguisedChat: 0x1C,
	cbSuggestions:   0x0F,
	cbPlayerRemove:  0x43,
	cbPlayerUpdate:  0x44,
	sbChat:          0x08,
	sbChatCommand:   0x06,
	sbKeepAlive:     0x1B,
	sbSuggestion:    0x0E,
	sbClientInfo:    0x0E,
}

// table776 是 26.2（协议 776）的包号表。
// 它和 26.1（775）的包结构一致，与 26.3（777）的差别是后者新增了
// post_effects 等几个包，导致配置阶段和游戏阶段的包号整体后移。
// 这里按 26.1 的表实现；如果实测有偏移，改这张表即可（流程代码不用动）。
var table776 = protoTable{
	name:    "26.2",
	version: 776,

	lgCbDisconnect: 0x00,
	lgCbEncrypt:    0x01,
	lgCbSuccess:    0x02,
	lgCbCompress:   0x03,
	lgCbCustomQ:    0x04,
	lgCbCookie:     0x05,
	lgSbStart:      0x00,
	lgSbKey:        0x01,
	lgSbAck:        0x03,
	lgSbCookieResp: 0x04,

	cfgCbDisconnect:   0x02,
	cfgCbFinish:       0x03,
	cfgCbKeepAlive:    0x04,
	cfgCbPing:         0x05,
	cfgCbRegistryData: 0x07,
	cfgCbKnownPacks:   0x0E,
	cfgCbConduct:      0x13,
	cfgSbClientInfo:   0x00,
	cfgSbFinish:       0x03,
	cfgSbKeepAlive:    0x04,
	cfgSbPong:         0x05,
	cfgSbKnownPacks:   0x07,
	cfgSbConduct:      0x09,

	cbDisconnect:    0x20,
	cbKeepAlive:     0x2C,
	cbLogin:         0x31,
	cbSystemChat:    0x79,
	cbPlayerChat:    0x3D,
	cbDisguisedChat: 0x1C,
	cbSuggestions:   0x0F,
	cbPlayerRemove:  0x45,
	cbPlayerUpdate:  0x46,
	sbChat:          0x09,
	sbChatCommand:   0x07,
	sbKeepAlive:     0x1C,
	sbSuggestion:    0x0F,
	sbClientInfo:    0x0E,
}

// tableFor 按版本名选表。
func tableFor(ver string) *protoTable {
	switch ver {
	case "1.21.11":
		return &table12111
	case "26.1", "26.2":
		return &table776
	default:
		return &table263
	}
}
