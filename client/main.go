// DisViewer — client exécutable.
// Se connecte au serveur web et reste en attente d'ordres.
// Dépendances : bibliothèque standard Go uniquement.
package main

import (
	"bufio"
	"encoding/json"
	"flag"
	"fmt"
	"hash/fnv"
	"net/http"
	"net/url"
	"os"
	"os/signal"
	"os/user"
	"runtime"
	"strings"
	"time"
)

const defaultServer = "http://localhost:3000"
const retryDelay = 2 * time.Second

type event struct {
	Type   string `json:"type"`
	ID     string `json:"id"`
	Status string `json:"status"`
	Action string `json:"action"`
	Text   string `json:"text"`
}

func main() {
	serverFlag := flag.String("server", envOr("DISVIEWER_SERVER", defaultServer), "adresse du serveur web (ex. http://192.168.1.10:3000)")
	nameFlag := flag.String("name", "", "nom affiché dans l'interface (défaut : nom de l'ordinateur)")
	flag.Parse()

	server := strings.TrimRight(strings.TrimSpace(*serverFlag), "/")
	if server == "" {
		server = defaultServer
	}

	name := strings.TrimSpace(*nameFlag)
	if name == "" {
		name = hostname()
	}

	id := stableID(name)
	fmt.Printf("DisViewer — client %q (id %s)\n", name, id)
	fmt.Printf("Serveur : %s\n", server)

	stop := make(chan os.Signal, 1)
	signal.Notify(stop, os.Interrupt)
	go func() {
		<-stop
		fmt.Println("\nArrêt du client.")
		os.Exit(0)
	}()

	for {
		err := connect(server, id, name)
		fmt.Printf("Connexion perdue ou impossible (%v)\n", err)
		fmt.Printf("Nouvelle tentative dans %s…\n", retryDelay)
		time.Sleep(retryDelay)
	}
}

func connect(server, id, name string) error {
	query := url.Values{}
	query.Set("id", id)
	query.Set("name", name)
	query.Set("os", runtime.GOOS)
	query.Set("arch", runtime.GOARCH)
	streamURL := server + "/api/client/stream?" + query.Encode()

	httpClient := &http.Client{Timeout: 0}
	resp, err := httpClient.Get(streamURL)
	if err != nil {
		return err
	}
	defer resp.Body.Close()

	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("le serveur a répondu %s", resp.Status)
	}

	fmt.Println("Connecté au serveur. En attente d'ordres…")

	scanner := bufio.NewScanner(resp.Body)
	scanner.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	for scanner.Scan() {
		line := strings.TrimSpace(scanner.Text())
		if !strings.HasPrefix(line, "data:") {
			continue
		}
		payload := strings.TrimSpace(strings.TrimPrefix(line, "data:"))
		var ev event
		if err := json.Unmarshal([]byte(payload), &ev); err != nil {
			continue
		}
		handleEvent(ev)
	}
	if err := scanner.Err(); err != nil {
		return err
	}
	return fmt.Errorf("flux fermé par le serveur")
}

func handleEvent(ev event) {
	switch ev.Type {
	case "hello":
		fmt.Printf("Statut : en attente (id %s)\n", ev.ID)
	case "order":
		// Les ordres arriveront ici (afficher un message, une image, etc.).
		fmt.Printf("Ordre reçu : %s %s\n", ev.Action, ev.Text)
	}
}

func hostname() string {
	if h, err := os.Hostname(); err == nil && h != "" {
		return h
	}
	return "client"
}

// stableID donne le même identifiant au client entre deux lancements,
// pour que l'interface retrouve son entrée.
func stableID(name string) string {
	who := ""
	if u, err := user.Current(); err == nil {
		who = u.Username
	}
	key := strings.ToLower(name) + "|" + strings.ToLower(who) + "|" + runtime.GOOS
	h := fnv.New64a()
	_, _ = h.Write([]byte(key))
	return fmt.Sprintf("%016x", h.Sum64())
}

func envOr(key, fallback string) string {
	if v := strings.TrimSpace(os.Getenv(key)); v != "" {
		return v
	}
	return fallback
}
