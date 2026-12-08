package main

import (
	"fmt"
	"os"
	"strconv"

	"exchange/internal/recovery"
)

func main() {
	dump := len(os.Args) > 1 && os.Args[1] == "dump"
	var dirs []string
	var lo uint64
	if dump {
		dirs = os.Args[2:]
	} else {
		lo, _ = strconv.ParseUint(os.Args[1], 10, 64)
		dirs = os.Args[2:]
	}
	for _, dir := range dirs {
		trades, err := recovery.ScanTrades(dir)
		if err != nil {
			fmt.Println(dir, "err", err)
			continue
		}
		if dump {
			for _, t := range trades {
				fmt.Printf("%s seq=%d trade=%d inst=%d px_ticks=%d qty_units=%d buy=%d sell=%d ts_ns=%d\n",
					dir, t.Seq, t.TradeID, t.InstrumentID, t.PriceTicks, t.QtyUnits,
					t.BuyOrderID, t.SellOrderID, t.TsNs)
			}
			continue
		}
		n, mx := 0, uint64(0)
		for _, t := range trades {
			if t.TradeID > lo {
				n++
				if t.TradeID > mx {
					mx = t.TradeID
				}
			}
		}
		fmt.Println(dir, "trades>", lo, ":", n, "max:", mx)
	}
}
