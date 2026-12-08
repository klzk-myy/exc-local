package main

import (
	"fmt"
	"os"

	"exchange/internal/recovery"
)

func main() {
	dir := os.Args[1]
	p, err := recovery.RecScanWalDir(dir, 0)
	if err != nil {
		fmt.Println("err:", err)
		return
	}
	for _, si := range p.Segments {
		data, _ := os.ReadFile(si.Path)
		_, entries, err := recovery.ScanSegment(data)
		if err != nil {
			continue
		}
		for _, e := range entries {
			switch e.Type {
			case recovery.EvOrderNew:
				o, err := recovery.DecodeOrderNew(e.Payload)
				if err == nil && o.OrderID >= 420 {
					fmt.Printf("%s seq=%d ORDER_NEW id=%d acct=%d inst=%d\n", si.Path, e.Seq, o.OrderID, o.AccountID, o.InstrumentID)
				}
			case recovery.EvOrderCancel:
				c, err := recovery.DecodeOrderCancel(e.Payload)
				if err == nil && c.OrderID >= 420 {
					fmt.Printf("%s seq=%d ORDER_CANCEL id=%d acct=%d reason=%d\n", si.Path, e.Seq, c.OrderID, c.AccountID, c.Reason)
				}
			case recovery.EvTrade:
				tr, err := recovery.DecodeTrade(e.Payload)
				if err == nil {
					fmt.Printf("%s seq=%d TRADE id=%d buy=%d sell=%d qty=%d ts=%d\n", si.Path, e.Seq, tr.TradeID, tr.BuyOrderID, tr.SellOrderID, tr.QtyUnits, e.TimestampNs)
				}
			}
		}
	}
}
