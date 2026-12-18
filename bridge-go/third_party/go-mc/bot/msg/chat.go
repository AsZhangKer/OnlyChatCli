package msg

import (
	"crypto/rand"
	"encoding/binary"
	"errors"
	"time"

	"github.com/google/uuid"

	"github.com/Tnze/go-mc/bot"
	"github.com/Tnze/go-mc/bot/basic"
	"github.com/Tnze/go-mc/bot/playerlist"
	"github.com/Tnze/go-mc/chat"
	"github.com/Tnze/go-mc/chat/sign"
	"github.com/Tnze/go-mc/data/packetid"
	pk "github.com/Tnze/go-mc/net/packet"
)

// The Manager is used to receive and send chat messages.
type Manager struct {
	c      *bot.Client
	p      *basic.Player
	pl     *playerlist.PlayerList
	events EventsHandler

	sign.SignatureCache
}

// New returns a new chat manager.
func New(c *bot.Client, p *basic.Player, pl *playerlist.PlayerList, events EventsHandler) *Manager {
	m := &Manager{
		c:              c,
		p:              p,
		pl:             pl,
		events:         events,
		SignatureCache: sign.NewSignatureCache(),
	}
	if events.SystemChat != nil {
		c.Events.AddListener(bot.PacketHandler{
			Priority: 64, ID: packetid.ClientboundSystemChat,
			F: m.handleSystemChat,
		})
	}
	if events.PlayerChatMessage != nil {
		c.Events.AddListener(bot.PacketHandler{
			Priority: 64, ID: packetid.ClientboundPlayerChat,
			F: m.handlePlayerChat,
		})
	}
	if events.DisguisedChat != nil {
		c.Events.AddListener(bot.PacketHandler{
			Priority: 64, ID: packetid.ClientboundDisguisedChat,
			F: m.handleDisguisedChat,
		})
	}
	return m
}

func (m *Manager) handleSystemChat(p pk.Packet) error {
	var msg chat.Message
	var overlay pk.Boolean
	if err := p.Scan(&msg, &overlay); err != nil {
		return err
	}
	return m.events.SystemChat(msg, bool(overlay))
}

func (m *Manager) handlePlayerChat(packet pk.Packet) error {
	var (
		sender          pk.UUID
		index           pk.VarInt
		signature       pk.Option[sign.Signature, *sign.Signature]
		body            sign.PackedMessageBody
		unsignedContent pk.Option[chat.Message, *chat.Message]
		filter          sign.FilterMask
		chatType        chat.Type
	)
	if err := packet.Scan(&sender, &index, &signature, &body, &unsignedContent, &filter, &chatType); err != nil {
		// 包结构和预期不符：这条消息读不出来，但绝不能因为这个把整条连接断掉
		// （以前这里 return err 会让 bot 直接掉线，然后前端自动重连，表现为“一有人说话就掉线”）
		return nil
	}

	// 先把能拿到的正文取出来。unsignedContent 有就用它，否则用签名体里的明文。
	// 注意：以前是先 body.Unpack 校验签名，失败就 InvalidChatPacket，
	// 但离线/第三方登录服的签名基本都是伪造的，这个校验永远过不了。
	var content chat.Message
	if unsignedContent.Has {
		content = unsignedContent.Val
	} else {
		content = chat.Text(body.PlainMsg)
	}

	// 发送者名字：查不到 PlayerInfo 就用 UUID 兜底，不影响显示
	senderInfo, hasInfo := m.pl.PlayerInfos[uuid.UUID(sender)]
	senderName := uuid.UUID(sender).String()
	if hasInfo && senderInfo.Name != "" {
		senderName = senderInfo.Name
	}

	// 签名能解就用解出来的，解不出来不影响下文
	unpackedMsg, unpackErr := body.Unpack(&m.SignatureCache)

	var validated bool
	if hasInfo && senderInfo.ChatSession != nil && unpackErr == nil {
		var message sign.Message
		message.Prev = sign.Prev{
			Index:   int(index),
			Sender:  uuid.UUID(sender),
			Session: senderInfo.ChatSession.SessionID,
		}
		message.Signature = signature.Pointer()
		message.MessageBody = unpackedMsg
		message.Unsigned = unsignedContent.Pointer()
		message.FilterMask = filter
		if senderInfo.ChatSession.VerifyAndUpdate(&message) {
			validated = true
			m.PopOrInsert(signature.Pointer(), message.LastSeen)
		}
	}

	// 用服务器给的 chat type 装饰；registry 对不上就用最朴素的 "<名字> 内容"
	if ct := m.p.WorldInfo.RegistryCodec.ChatType.FindByID(chatType.ID); ct != nil {
		content = chatType.Decorate(content, &ct.Chat)
	} else {
		content = chat.Message{
			Text: "<" + senderName + "> " + content.String(),
		}
	}
	return m.events.PlayerChatMessage(content, validated)
}

func (m *Manager) handleDisguisedChat(packet pk.Packet) error {
	var (
		message  chat.Message
		chatType chat.Type
	)
	if err := packet.Scan(&message, &chatType); err != nil {
		// 读不出来就跳过，不能断连
		return nil
	}

	if ct := m.p.WorldInfo.RegistryCodec.ChatType.FindByID(chatType.ID); ct != nil {
		message = chatType.Decorate(message, &ct.Chat)
	}
	return m.events.DisguisedChat(message)
}

// SendMessage send chat message to server.
// Doesn't support sending message with signature currently.
func (m *Manager) SendMessage(msg string) error {
	if len(msg) > 256 {
		return errors.New("message length greater than 256")
	}

	var salt int64
	if err := binary.Read(rand.Reader, binary.BigEndian, &salt); err != nil {
		return err
	}

	err := m.c.Conn.WritePacket(pk.Marshal(
		packetid.ServerboundChat,
		pk.String(msg),
		pk.Long(time.Now().UnixMilli()),
		pk.Long(salt),
		pk.Boolean(false), // signature
		sign.HistoryUpdate{
			Acknowledged: pk.NewFixedBitSet(20),
		},
	))
	return err
}

var (
	InvalidChatPacket       = errors.New("invalid chat packet")
	ValidationFailed  error = bot.DisconnectErr(chat.TranslateMsg("multiplayer.disconnect.chat_validation_failed"))
)
