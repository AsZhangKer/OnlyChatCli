package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"time"
)

// ─────────────────────────── 微软正版登录 ───────────────────────────
//
// 流程：MSA 设备码 → Xbox Live → XSTS → Minecraft 服务 → profile
// 全部用标准库的 HTTP + JSON 完成，不需要任何第三方 SDK。
//
// 缓存 refresh_token 到 %APPDATA%\Mistcraft\msa-<key>.json，
// 第二次连接就不用再走设备码。

const (
	msaClientIDEnv = "MISTCRAFT_CLIENT_ID"
	msaScope       = "XboxLive.signin offline_access"

	urlDeviceCode = "https://login.microsoftonline.com/consumers/oauth2/v2.0/devicecode"
	urlToken      = "https://login.microsoftonline.com/consumers/oauth2/v2.0/token"
	urlXBL        = "https://user.auth.xboxlive.com/user/authenticate"
	urlXSTS       = "https://xsts.auth.xboxlive.com/xsts/authorize"
	urlMCLogin    = "https://api.minecraftservices.com/authentication/login_with_xbox"
	urlMCProfile  = "https://api.minecraftservices.com/minecraft/profile"
)

// msaClientIDBuiltin 在源码中为空，正式版构建时由 build.bat 通过
// -ldflags "-X main.msaClientIDBuiltin=..." 从本机环境注入，不提交到仓库。
var msaClientIDBuiltin = ""

// msaClientID 优先读取运行环境；没有环境变量时使用发行版构建时注入的值。
// 本地开发可设置 MISTCRAFT_CLIENT_ID，或由前端从 config.json 的 msaClientId 注入。
func msaClientID() string {
	if v := strings.TrimSpace(os.Getenv(msaClientIDEnv)); v != "" {
		return v
	}
	return strings.TrimSpace(msaClientIDBuiltin)
}

func missingClientIDErr() error {
	return errors.New("未配置微软 Client ID：请设置环境变量 MISTCRAFT_CLIENT_ID，或在本地 config.json 中填写 msaClientId")
}

var httpc = &http.Client{Timeout: 40 * time.Second}

type msaCache struct {
	RefreshToken string `json:"refresh_token"`
	Name         string `json:"name"`
	UUID         string `json:"uuid"`
	UpdatedAt    int64  `json:"updated_at"`
}

// cacheFile 每个账户一份缓存文件，文件名用账户标识（邮箱）清洗后拼接。
//
// key 统一转小写：同一邮箱可能以不同大小写输入。
// 缓存用 key 作为文件名；不统一就可能读不到已有缓存，
// 表现就是「刚登录完，回去连服务器又说登录失效」。
func cacheFile(key string) string {
	dir := filepath.Join(os.Getenv("APPDATA"), "Mistcraft")
	_ = os.MkdirAll(dir, 0o755)
	safe := strings.Map(func(r rune) rune {
		switch r {
		case '\\', '/', ':', '*', '?', '"', '<', '>', '|':
			return '_'
		}
		return r
	}, strings.ToLower(strings.TrimSpace(key)))
	if safe == "" {
		safe = "default"
	}
	return filepath.Join(dir, "msa-"+safe+".json")
}

func loadCache(key string) *msaCache {
	b, err := os.ReadFile(cacheFile(key))
	if err != nil {
		return nil
	}
	var c msaCache
	if json.Unmarshal(b, &c) != nil || c.RefreshToken == "" {
		return nil
	}
	return &c
}

func saveCache(key string, c *msaCache) {
	c.UpdatedAt = time.Now().Unix()
	if b, err := json.MarshalIndent(c, "", "  "); err == nil {
		_ = os.WriteFile(cacheFile(key), b, 0o600)
	}
}

// postJSON 发一个 JSON POST 并把响应体解到 out。非 2xx 时返回带响应体的错误。
func postJSON(url string, headers map[string]string, body any, out any) error {
	var buf bytes.Buffer
	if body != nil {
		if err := json.NewEncoder(&buf).Encode(body); err != nil {
			return err
		}
	}
	req, err := http.NewRequest("POST", url, &buf)
	if err != nil {
		return err
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Accept", "application/json")
	for k, v := range headers {
		req.Header.Set(k, v)
	}
	resp, err := httpc.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return fmt.Errorf("HTTP %d: %s", resp.StatusCode, truncate(string(raw), 300))
	}
	return json.Unmarshal(raw, out)
}

func getJSON(url string, headers map[string]string, out any) error {
	req, err := http.NewRequest("GET", url, nil)
	if err != nil {
		return err
	}
	req.Header.Set("Accept", "application/json")
	for k, v := range headers {
		req.Header.Set(k, v)
	}
	resp, err := httpc.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return fmt.Errorf("HTTP %d: %s", resp.StatusCode, truncate(string(raw), 300))
	}
	return json.Unmarshal(raw, out)
}

// ── 1. 设备码 ──

type deviceCodeResp struct {
	DeviceCode      string `json:"device_code"`
	UserCode        string `json:"user_code"`
	VerificationURI string `json:"verification_uri"`
	ExpiresIn       int    `json:"expires_in"`
	Interval        int    `json:"interval"`
	Message         string `json:"message"`
}

// requestDeviceCode 申请设备码，并把 user_code 通过 msa_code 事件推给前端。
func requestDeviceCode(sessionID string) (*deviceCodeResp, error) {
	clientID := msaClientID()
	if clientID == "" {
		return nil, missingClientIDErr()
	}
	form := "client_id=" + clientID + "&scope=" + strings.ReplaceAll(msaScope, " ", "%20")
	req, err := http.NewRequest("POST", urlDeviceCode, strings.NewReader(form))
	if err != nil {
		return nil, err
	}
	req.Header.Set("Content-Type", "application/x-www-form-urlencoded")

	resp, err := httpc.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if resp.StatusCode != 200 {
		return nil, fmt.Errorf("设备码申请失败 HTTP %d: %s", resp.StatusCode, truncate(string(raw), 300))
	}
	var dc deviceCodeResp
	if err := json.Unmarshal(raw, &dc); err != nil {
		return nil, err
	}
	if dc.Interval <= 0 {
		dc.Interval = 5
	}
	logf("info", "auth", "device code user_code=%s url=%s interval=%d", dc.UserCode, dc.VerificationURI, dc.Interval)

	// 通知前端展示授权码
	emitSession(sessionID, map[string]any{
		"ev":       "msa_code",
		"userCode": dc.UserCode,
		"url":      dc.VerificationURI,
	})
	return &dc, nil
}

// pollDeviceToken 轮询换取 access_token（设备码授权完成后返回）。
// 返回的是完整的令牌响应，因为写 azalea 缓存时需要 token_type/scope/expires_in/user_id，
// 只留 access_token 和 refresh_token 是不够的。
func pollDeviceToken(dc *deviceCodeResp) (*azMSAData, error) {
	start := time.Now()
	deadline := start.Add(time.Duration(dc.ExpiresIn) * time.Second)
	if dc.ExpiresIn <= 0 {
		deadline = start.Add(15 * time.Minute)
	}
	for time.Now().Before(deadline) {
		time.Sleep(time.Duration(dc.Interval) * time.Second)

		clientID := msaClientID()
		if clientID == "" {
			return nil, missingClientIDErr()
		}
		form := "grant_type=urn:ietf:params:oauth:grant-type:device_code" +
			"&client_id=" + clientID +
			"&device_code=" + dc.DeviceCode
		req, e := http.NewRequest("POST", urlToken, strings.NewReader(form))
		if e != nil {
			return nil, e
		}
		req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
		resp, e := httpc.Do(req)
		if e != nil {
			logf("warn", "auth", "token poll error: %v", e)
			continue // 网络抖动，继续轮询
		}
		raw, _ := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
		resp.Body.Close()

		if resp.StatusCode == 200 {
			var t struct {
				TokenType    string `json:"token_type"`
				ExpiresIn    int64  `json:"expires_in"`
				Scope        string `json:"scope"`
				AccessToken  string `json:"access_token"`
				RefreshToken string `json:"refresh_token"`
				UserID       string `json:"user_id"`
			}
			if err := json.Unmarshal(raw, &t); err != nil {
				return nil, err
			}
			return &azMSAData{
				TokenType:    t.TokenType,
				ExpiresIn:    t.ExpiresIn,
				Scope:        t.Scope,
				AccessToken:  t.AccessToken,
				RefreshToken: t.RefreshToken,
				UserID:       t.UserID,
			}, nil
		}

		var e2 struct {
			Error string `json:"error"`
		}
		_ = json.Unmarshal(raw, &e2)
		switch e2.Error {
		case "authorization_pending":
			// 每 30 秒提醒一次还在等，避免用户以为卡死
			if int(time.Since(start).Seconds())%30 < dc.Interval {
				logf("info", "auth", "still waiting for authorization (%ds elapsed, code=%s)",
					int(time.Since(start).Seconds()), dc.UserCode)
			}
			continue
		case "slow_down":
			dc.Interval += 2
			logf("debug", "auth", "server asked to slow down, interval=%ds", dc.Interval)
			continue
		case "expired_token":
			logf("error", "auth", "device code expired")
			return nil, errors.New("设备码已过期，请重新尝试登录")
		case "authorization_declined":
			logf("error", "auth", "authorization declined by user")
			return nil, errors.New("授权被拒绝")
		default:
			logf("error", "auth", "token endpoint error: %s", truncate(string(raw), 300))
			return nil, fmt.Errorf("令牌获取失败: %s", truncate(string(raw), 300))
		}
	}
	return nil, errors.New("等待授权超时")
}

// refreshMSAToken 用 refresh_token 换新 access_token
func refreshMSAToken(refreshToken string) (*azMSAData, error) {
	clientID := msaClientID()
	if clientID == "" {
		return nil, missingClientIDErr()
	}
	form := "grant_type=refresh_token&client_id=" + clientID +
		"&refresh_token=" + refreshToken + "&scope=" + strings.ReplaceAll(msaScope, " ", "%20")
	req, e := http.NewRequest("POST", urlToken, strings.NewReader(form))
	if e != nil {
		return nil, e
	}
	req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	resp, e := httpc.Do(req)
	if e != nil {
		return nil, e
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if resp.StatusCode != 200 {
		return nil, fmt.Errorf("刷新令牌失败 HTTP %d: %s", resp.StatusCode, truncate(string(raw), 200))
	}
	var t struct {
		TokenType    string `json:"token_type"`
		ExpiresIn    int64  `json:"expires_in"`
		Scope        string `json:"scope"`
		AccessToken  string `json:"access_token"`
		RefreshToken string `json:"refresh_token"`
		UserID       string `json:"user_id"`
	}
	if err := json.Unmarshal(raw, &t); err != nil {
		return nil, err
	}
	rt := t.RefreshToken
	if rt == "" {
		rt = refreshToken // 微软有时不返回新的 refresh_token，沿用旧的
	}
	return &azMSAData{
		TokenType:    t.TokenType,
		ExpiresIn:    t.ExpiresIn,
		Scope:        t.Scope,
		AccessToken:  t.AccessToken,
		RefreshToken: rt,
		UserID:       t.UserID,
	}, nil
}

// ── 2. Xbox Live → XSTS → Minecraft ──

func xblAuth(msaToken string) (token, uhs string, err error) {
	body := map[string]any{
		"Properties": map[string]any{
			"AuthMethod": "RPS",
			"SiteName":   "user.auth.xboxlive.com",
			"RpsTicket":  "d=" + msaToken,
		},
		"RelyingParty": "http://auth.xboxlive.com",
		"TokenType":    "JWT",
	}
	var out struct {
		Token         string `json:"Token"`
		DisplayClaims struct {
			XUI []struct {
				Uhs string `json:"uhs"`
			} `json:"xui"`
		} `json:"DisplayClaims"`
	}
	if err := postJSON(urlXBL, nil, body, &out); err != nil {
		return "", "", fmt.Errorf("Xbox Live 认证失败: %w", err)
	}
	if out.Token == "" || len(out.DisplayClaims.XUI) == 0 {
		return "", "", errors.New("Xbox Live 返回内容不完整")
	}
	return out.Token, out.DisplayClaims.XUI[0].Uhs, nil
}

func xstsAuth(xblToken string) (token, uhs string, err error) {
	body := map[string]any{
		"Properties": map[string]any{
			"SandboxId":  "RETAIL",
			"UserTokens": []string{xblToken},
		},
		"RelyingParty": "rp://api.minecraftservices.com/",
		"TokenType":    "JWT",
	}
	var out struct {
		Token         string `json:"Token"`
		DisplayClaims struct {
			XUI []struct {
				Uhs string `json:"uhs"`
			} `json:"xui"`
		} `json:"DisplayClaims"`
	}
	if err := postJSON(urlXSTS, nil, body, &out); err != nil {
		// XSTS 失败常见原因：该微软账号没有 Xbox 档案，或未成年账号受限
		msg := err.Error()
		if strings.Contains(msg, "2148916233") {
			return "", "", errors.New("这个微软账号还没有 Xbox 档案，请先在 xbox.com 创建")
		}
		if strings.Contains(msg, "2148916238") {
			return "", "", errors.New("未成年账号需要先在 Xbox 家庭里加入")
		}
		return "", "", fmt.Errorf("XSTS 认证失败: %w", err)
	}
	if out.Token == "" || len(out.DisplayClaims.XUI) == 0 {
		return "", "", errors.New("XSTS 返回内容不完整")
	}
	return out.Token, out.DisplayClaims.XUI[0].Uhs, nil
}

func mcAuth(xstsToken, uhs string) (*azMCAData, error) {
	body := map[string]any{
		"identityToken": "XBL3.0 x=" + uhs + ";" + xstsToken,
	}
	var out struct {
		Username    string   `json:"username"`
		Roles       []string `json:"roles"`
		AccessToken string   `json:"access_token"`
		TokenType   string   `json:"token_type"`
		ExpiresIn   int64    `json:"expires_in"`
	}
	if err := postJSON(urlMCLogin, nil, body, &out); err != nil {
		return nil, fmt.Errorf("Minecraft 认证失败: %w", err)
	}
	if out.AccessToken == "" {
		return nil, errors.New("Minecraft 认证未返回令牌")
	}
	return &azMCAData{
		Username:    out.Username,
		Roles:       out.Roles,
		AccessToken: out.AccessToken,
		TokenType:   out.TokenType,
		ExpiresIn:   out.ExpiresIn,
	}, nil
}

func mcProfile(mcToken string) (name, uuid string, err error) {
	var out struct {
		ID   string `json:"id"`
		Name string `json:"name"`
	}
	if err := getJSON(urlMCProfile, map[string]string{
		"Authorization": "Bearer " + mcToken,
	}, &out); err != nil {
		return "", "", fmt.Errorf("获取 Minecraft 档案失败: %w", err)
	}
	if out.Name == "" {
		return "", "", errors.New("这个账号没有 Minecraft 正版授权")
	}
	return out.Name, out.ID, nil
}

// microsoftAuth 完整正版登录，返回 (mc access token, 玩家名, uuid, error)
func microsoftAuth(cacheKey, hint string) (token, name, uuid string, err error) {
	return microsoftAuthForSession("main", cacheKey, hint)
}

func microsoftAuthForSession(sessionID, cacheKey, hint string) (token, name, uuid string, err error) {
	if msaClientID() == "" {
		return "", "", "", missingClientIDErr()
	}
	key := cacheKey
	if key == "" {
		key = hint
	}
	if key == "" {
		key = "default"
	}

	// 先试缓存里的 refresh_token
	if c := loadCache(key); c != nil {
		logf("info", "auth", "trying cached refresh token for %s", key)
		if at, e := refreshMSAToken(c.RefreshToken); e == nil {
			if tok, n, u, e2 := finishLogin(at, key, c); e2 == nil {
				return tok, n, u, nil
			} else {
				logf("warn", "auth", "cached token path failed: %v", e2)
			}
		} else {
			logf("warn", "auth", "refresh token rejected: %v", e)
		}
	}

	// 走设备码
	dc, err := requestDeviceCode(sessionID)
	if err != nil {
		return "", "", "", err
	}
	at, err := pollDeviceToken(dc)
	if err != nil {
		return "", "", "", err
	}
	return finishLogin(at, key, nil)
}

// finishLogin 从 MSA access token 一路拿到 Minecraft 档案，并写缓存
func finishLogin(msa *azMSAData, key string, old *msaCache) (token, name, uuid string, err error) {
	if msa == nil || msa.AccessToken == "" {
		return "", "", "", errors.New("微软登录令牌为空")
	}

	logf("info", "auth", "stage: xbox live")
	xbl, _, err := xblAuth(msa.AccessToken)
	if err != nil {
		logf("error", "auth", "xbl failed: %v", err)
		return "", "", "", err
	}
	logf("info", "auth", "stage: xsts")
	xsts, uhs, err := xstsAuth(xbl)
	if err != nil {
		logf("error", "auth", "xsts failed: %v", err)
		return "", "", "", err
	}
	logf("info", "auth", "stage: minecraft services (uhs=%s)", uhs)
	mca, err := mcAuth(xsts, uhs)
	if err != nil {
		logf("error", "auth", "mc auth failed: %v", err)
		return "", "", "", err
	}
	logf("info", "auth", "stage: profile")
	name, uuid, err = mcProfile(mca.AccessToken)
	if err != nil {
		logf("error", "auth", "profile failed: %v", err)
		return "", "", "", err
	}

	c := &msaCache{RefreshToken: msa.RefreshToken, Name: name, UUID: uuid}
	if old != nil && c.RefreshToken == "" {
		c.RefreshToken = old.RefreshToken
	}
	saveCache(key, c)

	// 顺手写一份 azalea 格式的缓存：Rust 后端（26.x）读这一份，
	// 用户授权一次两个后端都能用，不用切来切去重新登录。
	writeAzaleaCache(key, msa, xbl, uhs, mca, name, uuid)
	logf("info", "auth", "microsoft login ok name=%s uuid=%s", name, uuid)
	return mca.AccessToken, name, uuid, nil
}
