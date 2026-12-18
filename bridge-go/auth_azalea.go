package main

// 把一次成功的正版登录结果，额外写一份 azalea 能读的缓存。
//
// 为什么要这么做：Go 后端（go-mc，1.20.1）和 Rust 后端（azalea，26.x）是两套
// 完全独立的实现，正版登录各自为政。用户授权一次之后，如果切到 Rust 后端还要
// 再走一遍设备码，体验很差。这里让 Go 登录成功后顺手写一份 azalea 格式的缓存，
// Rust 启动时直接读，两个后端共用同一份登录。
//
// 格式必须和 azalea-auth 的 CachedAccount 逐字段对上，关键点：
//   - 顶层是数组
//   - 每项 { cache_key, msa, xbl, mca, profile }
//   - msa/xbl/mca 都是 { expires_at: <unix 秒>, data: {...} }
//   - azalea 的 auth() 在 mca 未过期时直接用这份缓存，完全不联网
//
// 缓存文件路径和 Rust 后端约定的保持一致，见 azaleaCachePath()。

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"time"
)

// azExpiring 对应 azalea 的 ExpiringValue<T>：一个带过期时间的值
type azExpiring struct {
	ExpiresAt int64 `json:"expires_at"`
	Data      any   `json:"data"`
}

// azMSAData 对应 azalea 的 AccessTokenResponse（微软 OAuth2 令牌）
type azMSAData struct {
	TokenType    string `json:"token_type"`
	ExpiresIn    int64  `json:"expires_in"`
	Scope        string `json:"scope"`
	AccessToken  string `json:"access_token"`
	RefreshToken string `json:"refresh_token"`
	UserID       string `json:"user_id"`
}

// azXBLData 对应 azalea 的 XboxLiveAuth：只要 token 和 uhs
type azXBLData struct {
	Token    string `json:"token"`
	UserHash string `json:"user_hash"`
}

// azMCAData 对应 azalea 的 MinecraftAuthResponse
type azMCAData struct {
	Username    string   `json:"username"`
	Roles       []string `json:"roles"`
	AccessToken string   `json:"access_token"`
	TokenType   string   `json:"token_type"`
	ExpiresIn   int64    `json:"expires_in"`
}

// azProfile 对应 azalea 的 ProfileResponse。
// id 必须是带连字符的 UUID —— 微软 API 给的是 32 位裸 hex，azalea 的 uuid
// 反序列化虽然也认裸 hex，但统一成标准格式更保险。
type azProfile struct {
	ID    string `json:"id"`
	Name  string `json:"name"`
	Skins []any  `json:"skins"`
	Capes []any  `json:"capes"`
}

// azCachedAccount 对应 azalea 的 CachedAccount
type azCachedAccount struct {
	CacheKey string     `json:"cache_key"`
	MSA      azExpiring `json:"msa"`
	XBL      azExpiring `json:"xbl"`
	MCA      azExpiring `json:"mca"`
	Profile  azProfile  `json:"profile"`
}

// azaleaCachePath 是 Rust 后端读的那份缓存。
// 放在和 Go 自己缓存同一个目录下，卸载/清理时一起走。
func azaleaCachePath() string {
	dir := filepath.Join(os.Getenv("APPDATA"), "Mistcraft", "msa-cache")
	_ = os.MkdirAll(dir, 0o755)
	return filepath.Join(dir, "azalea-auth.json")
}

// withHyphens 把 32 位裸 hex 补成 8-4-4-4-12 的标准 UUID 写法
func withHyphens(id string) string {
	s := strings.ReplaceAll(strings.TrimSpace(id), "-", "")
	if len(s) != 32 {
		return id // 格式不认识就原样返回，别把数据弄坏
	}
	return s[0:8] + "-" + s[8:12] + "-" + s[12:16] + "-" + s[16:20] + "-" + s[20:32]
}

// writeAzaleaCache 写一份完整的 azalea 缓存。
// 任何一步数据不全就整体放弃并记日志——宁可不写，也不要写半份让 Rust 读到坏数据。
func writeAzaleaCache(cacheKey string, msa *azMSAData, xblToken, xblUhs string, mca *azMCAData, name, uuid string) {
	// 和 cacheFile() 保持一致，统一小写，避免大小写不同的 key 写成两条记录、
	// 读的时候按另一种大小写查不到（表现就是「登录完又提示失效」）。
	cacheKey = strings.ToLower(strings.TrimSpace(cacheKey))
	if cacheKey == "" {
		cacheKey = "default"
	}
	if msa == nil || mca == nil || mca.AccessToken == "" || name == "" || uuid == "" {
		logf("warn", "auth", "azalea cache skipped: incomplete login data")
		return
	}

	now := time.Now().Unix()
	// msa 的有效期用服务器给的 expires_in（秒）；没给就按 1 小时算
	msaTTL := msa.ExpiresIn
	if msaTTL <= 0 {
		msaTTL = 3600
	}
	mcaTTL := mca.ExpiresIn
	if mcaTTL <= 0 {
		mcaTTL = 86400 // MC token 通常 24 小时
	}

	acc := azCachedAccount{
		CacheKey: cacheKey,
		MSA: azExpiring{
			ExpiresAt: now + msaTTL,
			Data:      *msa,
		},
		XBL: azExpiring{
			ExpiresAt: now + msaTTL, // XBL token 寿命和 MSA 差不多，过期了 azalea 会自己换
			Data: azXBLData{
				Token:    xblToken,
				UserHash: xblUhs,
			},
		},
		MCA: azExpiring{
			ExpiresAt: now + mcaTTL,
			Data:      *mca,
		},
		Profile: azProfile{
			ID:    withHyphens(uuid),
			Name:  name,
			Skins: []any{},
			Capes: []any{},
		},
	}

	// 文件里可能有别的账号，读出来合并，别把别人的登录冲掉
	var list []azCachedAccount
	path := azaleaCachePath()
	if raw, err := os.ReadFile(path); err == nil {
		_ = json.Unmarshal(raw, &list)
	}
	replaced := false
	for i := range list {
		if strings.EqualFold(list[i].CacheKey, cacheKey) {
			list[i] = acc
			replaced = true
			break
		}
	}
	if !replaced {
		list = append(list, acc)
	}

	raw, err := json.MarshalIndent(list, "", "  ")
	if err != nil {
		logf("error", "auth", "azalea cache marshal failed: %v", err)
		return
	}
	if err := os.WriteFile(path, raw, 0o600); err != nil {
		logf("error", "auth", "azalea cache write failed: %v", err)
		return
	}
	logf("info", "auth", "azalea cache written for %s (rust backend can reuse this login)", cacheKey)
}
