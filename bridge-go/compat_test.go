package main

import (
	"bytes"
	"strings"
	"testing"
)

func TestStyledComponents(t *testing.T) {
	plain, ansi := formatJSONComponent(`{"text":"A","color":"#123456","bold":true,"extra":[{"text":"B","color":"red","bold":false},{"translate":"test.unknown","fallback":"[%2$s:%1$s]","with":[{"text":"C","color":"gold"},"D"]}]}`)
	if plain != "AB[D:C]" {
		t.Fatalf("plain=%q", plain)
	}
	for _, want := range []string{"\x1b[38;2;18;52;86m\x1b[1mA", "\x1b[0m\x1b[38;2;255;85;85mB", "\x1b[38;2;255;170;0m\x1b[1mC"} {
		if !strings.Contains(ansi, want) {
			t.Fatalf("missing %q in %q", want, ansi)
		}
	}
	if !strings.HasSuffix(ansi, ansiReset) {
		t.Fatal("unterminated style")
	}
}

func TestComponentTranslationsAndPlaceholders(t *testing.T) {
	cases := []struct {
		name string
		json string
		want string
	}{
		{"vanilla-key", `{"translate":"multiplayer.player.joined","with":[{"text":"Steve","color":"gold"}]}`, "Steve加入了游戏"},
		{"indexed-arg", `{"translate":"book.pageIndicator","with":["2","5"]}`, "第2页/共5页"},
		{"death-message", `{"translate":"death.attack.generic.player","with":["A","B"]}`, "A死于B"},
		{"keybind", `{"keybind":"key.jump"}`, "跳跃"},
		{"fallback-args", `{"translate":"plugin.unknown","fallback":"%2$s / %[1]s","with":["A","B"]}`, "B / A"},
		{"plugin-args-only", `{"translate":"plugin.unknown","with":["你好","世界"]}`, "你好 世界"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			plain, _ := formatJSONComponent(tc.json)
			if plain != tc.want {
				t.Fatalf("plain = %q, want %q", plain, tc.want)
			}
		})
	}
	// Newer key absent from the bundled 1.20 language map.
	plain, _ := formatJSONComponent(`{"translate":"multiplayer.player.joined.renamed","with":["New","Old"]}`)
	if plain != "New（之前被称为Old）加入了游戏" {
		t.Fatalf("renamed join = %q", plain)
	}
}

func TestRecentWireIDs(t *testing.T) {
	def, err := LoadProtoDefByVersion("26.3")
	if err != nil {
		t.Fatal(err)
	}
	for _, tc := range []struct {
		phase, dir, name string
		id               int32
	}{
		{"play", "toClient", "player_chat", 66}, {"play", "toClient", "position", 73}, {"play", "toClient", "start_configuration", 120},
		{"play", "toServer", "chat_session_update", 10}, {"play", "toServer", "chat_command_signed", 8}, {"play", "toServer", "teleport_confirm", 0},
	} {
		if id, ok := def.PacketID(tc.phase, tc.dir, tc.name); !ok || id != tc.id {
			t.Errorf("%s: got %d want %d", tc.name, id, tc.id)
		}
	}
}

func TestChatWindow(t *testing.T) {
	var s chatSigning
	for i := 1; i <= 22; i++ {
		s.track(770, "", bytes.Repeat([]byte{byte(i)}, 256))
	}
	bits, sigs, c := s.acknowledgements()
	if !bytes.Equal(bits, []byte{255, 255, 15}) || len(sigs) != 20 || sigs[0][0] != 3 || sigs[19][0] != 22 || s.pending != 22 || c != 193 {
		t.Fatalf("unexpected ack window: %v %d %d", bits, s.pending, c)
	}
}
