// wsgreeks is a dev harness: holds a greeks@{underlying} WS
// subscription open so the GreeksFeed activates its contract series —
// dev-only verification tooling, not a production client.
//
// Auth: greeks@ is premium-bundle gated — an HMAC API key signed per
// the §8.7 canonical request (ts\nWS\n/path\nsha256hex(keyid)).
package main

import (
	"crypto/hmac"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"flag"
	"fmt"
	"log"
	"net/url"
	"os"
	"os/signal"
	"strconv"
	"syscall"
	"time"

	"github.com/gorilla/websocket"
)

func main() {
	addr := flag.String("addr", "ws://127.0.0.1:8081/ws/v1/marketdata", "marketdata WS endpoint")
	channel := flag.String("channel", "greeks@EUR/USD", "channel to bind")
	keyID := flag.String("key", "", "ak_ key id (HMAC)")
	secret := flag.String("secret", "", "HMAC secret for -key")
	flag.Parse()

	u, err := url.Parse(*addr)
	if err != nil {
		log.Fatalf("addr: %v", err)
	}
	c, _, err := websocket.DefaultDialer.Dial(*addr, nil)
	if err != nil {
		log.Fatalf("dial %s: %v", *addr, err)
	}
	defer c.Close()

	if *keyID != "" {
		ts := strconv.FormatInt(time.Now().Unix(), 10)
		bodyHash := sha256.Sum256([]byte(*keyID))
		canonical := ts + "\nWS\n" + u.RequestURI() + "\n" + hex.EncodeToString(bodyHash[:])
		mac := hmac.New(sha256.New, []byte(*secret))
		mac.Write([]byte(canonical))
		sig := base64.RawURLEncoding.EncodeToString(mac.Sum(nil))
		auth := fmt.Sprintf(
			`{"action":"authenticate","protocol_version":1,"token":%q,"signature":%q,"timestamp":%q}`,
			*keyID, sig, ts)
		if err := c.WriteMessage(websocket.TextMessage, []byte(auth)); err != nil {
			log.Fatalf("authenticate: %v", err)
		}
		c.SetReadDeadline(time.Now().Add(5 * time.Second))
		if _, ack, err := c.ReadMessage(); err == nil {
			log.Printf("auth: %s", ack)
		}
	}

	sub := fmt.Sprintf(`{"action":"subscribe","channels":[%q]}`, *channel)
	if err := c.WriteMessage(websocket.TextMessage, []byte(sub)); err != nil {
		log.Fatalf("subscribe: %v", err)
	}
	log.Printf("subscribed %s on %s — holding", *channel, *addr)

	sig := make(chan os.Signal, 1)
	signal.Notify(sig, syscall.SIGINT, syscall.SIGTERM)
	done := make(chan struct{})

	go func() {
		defer close(done)
		for {
			c.SetReadDeadline(time.Now().Add(120 * time.Second))
			_, msg, err := c.ReadMessage()
			if err != nil {
				log.Printf("read: %v", err)
				return
			}
			log.Printf("%s", msg)
		}
	}()

	select {
	case <-sig:
	case <-done:
	}
	_ = c.WriteMessage(websocket.TextMessage,
		[]byte(fmt.Sprintf(`{"action":"unsubscribe","channels":[%q]}`, *channel)))
}
