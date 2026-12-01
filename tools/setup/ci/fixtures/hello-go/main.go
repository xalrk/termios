package main

import (
	"fmt"
	"sort"
	"strings"
)

func main() {
	words := strings.Fields("c a b a")
	sort.Strings(words)
	fmt.Println("hello from Go:", strings.Join(words, ","))
}
