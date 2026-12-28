// Fixed local benchmark. Each connection drains a batch before sending the next.
package main

import (
	"bufio"
	"bytes"
	"fmt"
	"io"
	"net"
	"os"
	"sort"
	"strconv"
	"sync"
	"time"
)

func check(err error) {
	if err != nil {
		panic(err)
	}
}
func main() {
	port, err := strconv.ParseUint(os.Args[1], 10, 16)
	check(err)
	peers, err := strconv.Atoi(os.Args[2])
	check(err)
	body, err := os.ReadFile(os.Args[3])
	check(err)
	duration, err := time.ParseDuration(os.Args[4])
	check(err)
	req := []byte("GET / HTTP/1.1\r\nHost: alpha.test\r\n\r\n")
	profile := os.Args[5:]
	peerStats := len(profile) > 0 && profile[0] == "peer-stats"
	if peerStats {
		profile = profile[1:]
	}
	depth := 1
	if len(profile) >= 2 && profile[0] == "pipeline" {
		depth, err = strconv.Atoi(profile[1])
		check(err)
		if depth < 1 {
			panic("pipeline must be positive")
		}
		profile = profile[2:]
	}
	if len(profile) > 0 {
		switch profile[0] {
		case "headers":
			req = []byte("GET / HTTP/1.1\r\nHost: alpha.test\r\n" +
				"User-Agent: Syntrel-Bench/1.0\r\nAccept: text/plain, */*;q=0.8\r\n" +
				"Accept-Language: en-US,en;q=0.9\r\nCache-Control: no-cache\r\n" +
				"Connection: keep-alive\r\n\r\n")
		case "field":
			if len(profile) != 2 {
				panic("expected field width")
			}
			width, err := strconv.Atoi(profile[1])
			check(err)
			if width < 0 || width > 16314 {
				panic("field width must be 0..16314")
			}
			req = []byte("GET / HTTP/1.1\r\nHost: alpha.test\r\nX-Data: ")
			req = append(req, bytes.Repeat([]byte{'x'}, width)...)
			req = append(req, "\r\nConnection: keep-alive\r\n\r\n"...)
		default:
			panic("unknown request profile")
		}
	}
	if depth > 1 {
		req = bytes.Repeat(req, depth)
	}
	var ready, done sync.WaitGroup
	ready.Add(peers)
	done.Add(peers)
	start := make(chan struct{})
	var until time.Time
	samples := make([][]int64, peers)
	for i := range samples {
		go func(i int) {
			defer done.Done()
			c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", port), 3*time.Second)
			check(err)
			defer c.Close()
			check(c.SetDeadline(time.Now().Add(duration + 10*time.Second)))
			r := bufio.NewReader(c)
			dst := make([]byte, len(body))
			readResponse := func() {
				line, e := r.ReadSlice('\n')
				check(e)
				if !bytes.HasPrefix(line, []byte("HTTP/1.1 200 ")) {
					panic(string(line))
				}
				length := -1
				for {
					line, e = r.ReadSlice('\n')
					check(e)
					if len(line) == 2 {
						break
					}
					if len(line) > 15 && bytes.EqualFold(line[:15], []byte("Content-Length:")) {
						length, e = strconv.Atoi(string(bytes.TrimSpace(line[15:])))
						check(e)
					}
				}
				if length != len(body) {
					panic(fmt.Sprintf("length %d", length))
				}
				_, e = io.ReadFull(r, dst)
				check(e)
				if !bytes.Equal(body, dst) {
					panic("wrong body")
				}
			}
			for j := 0; j < 100; j += depth {
				_, e := c.Write(req)
				check(e)
				for k := 0; k < depth; k++ {
					readResponse()
				}
			}
			ts := make([]int64, 0, 500000/peers)
			ready.Done()
			<-start
			for time.Now().Before(until) {
				t := time.Now()
				_, e := c.Write(req)
				check(e)
				for k := 0; k < depth; k++ {
					readResponse()
					ts = append(ts, time.Since(t).Nanoseconds())
				}
			}
			samples[i] = ts
		}(i)
	}
	ready.Wait()
	t := time.Now()
	until = t.Add(duration)
	close(start)
	done.Wait()
	elapsed := time.Since(t).Seconds()
	var all []int64
	for _, s := range samples {
		all = append(all, s...)
	}
	sort.Slice(all, func(i, j int) bool { return all[i] < all[j] })
	fmt.Printf("%d,%.0f,%.3f,%.3f", len(all), float64(len(all))/elapsed, float64(all[len(all)/2])/1e6, float64(all[len(all)*99/100])/1e6)

	if peerStats {
		// Sort only after stopping the clock. Each connection gets one vote.
		counts := make([]int, len(samples))
		tails := make([]int64, len(samples))
		for i, times := range samples {
			if len(times) == 0 {
				panic("connection without samples: increase duration")
			}
			sort.Slice(times, func(a, b int) bool { return times[a] < times[b] })
			counts[i] = len(times)
			tails[i] = times[len(times)*99/100]
		}
		sort.Ints(counts)
		sort.Slice(tails, func(a, b int) bool { return tails[a] < tails[b] })
		mid := float64(tails[(peers-1)/2]+tails[peers/2]) / 2
		fmt.Printf(",%d,%d,%.3f,%.3f,%.3f", counts[0], counts[peers-1], float64(tails[0])/1e6, mid/1e6, float64(tails[peers-1])/1e6)
	}
	fmt.Println()
}
