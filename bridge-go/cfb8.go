// CFB8 流密码实现。
//
// Go 标准库的 cipher.NewCFBEncrypter 是「整块反馈」（一次处理一个 block），
// 而 Minecraft 协议用的是 CFB8（每次只反馈 1 个字节），两者输出不一样，
// 用错会导致发出去的包在服务器端整个解不开。
package main

import "crypto/cipher"

type cfb8 struct {
	block   cipher.Block
	sr      [16]byte
	decrypt bool
}

func newCFB8(block cipher.Block, iv []byte, decrypt bool) *cfb8 {
	c := &cfb8{block: block, decrypt: decrypt}
	copy(c.sr[:], iv)
	return c
}

func (c *cfb8) XORKeyStream(dst, src []byte) {
	if dst == nil {
		dst = src
	}
	var enc [16]byte
	for i := 0; i < len(src); i++ {
		c.block.Encrypt(enc[:], c.sr[:])
		plain := src[i]
		out := plain ^ enc[0]
		dst[i] = out

		// 移位寄存器左移一字节；加密时塞密文，解密时塞密文（也就是输入）
		copy(c.sr[:], c.sr[1:])
		if c.decrypt {
			c.sr[15] = plain
		} else {
			c.sr[15] = out
		}
	}
}
