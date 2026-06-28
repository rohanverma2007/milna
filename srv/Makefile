# milna relay — Makefile
#
# the relay is pure-stdlib Go in relay.go (package main). signal.go is the
# OLD webrtc-era signaling server and is NOT part of this build — so we
# build relay.go BY NAME, never the whole directory (both are package main
# and would conflict).
#
# common targets:
#   make              # build native ./milna-relay
#   make netbsd       # cross-compile for the VPS (netbsd/amd64)
#   make deploy       # build for netbsd + scp + restart the rc.d service
#   make run          # build + run locally
#   make clean

# ---- config (override on the command line, e.g. make deploy HOST=1.2.3.4) ----
BIN        := milna-relay
SRC        := relay.go
HOST       := rsap.sh          # ssh host of the relay VPS
SSH_USER   := root             # ssh user (you used root earlier)
REMOTE_BIN := /usr/pkg/bin/milna   # where the binary lives on the box
RC_SERVICE := milna            # /etc/rc.d/<name>
DOAS       := doas             # privilege tool on the box (doas on NetBSD)

# NetBSD VPS target. change GOARCH if your box isn't amd64.
NB_GOOS    := netbsd
NB_GOARCH  := amd64

# strip + trim flags for a smaller static-ish binary
GOFLAGS    := -trimpath
LDFLAGS    := -s -w

.PHONY: all build netbsd run deploy restart logs clean fmt vet

all: build

# native build (your dev machine)
build:
	go126 build $(GOFLAGS) -ldflags "$(LDFLAGS)" -o $(BIN) $(SRC)
	@echo "built ./$(BIN)"

# cross-compile for the NetBSD VPS
netbsd:
	GOOS=$(NB_GOOS) GOARCH=$(NB_GOARCH) \
	    go126 build $(GOFLAGS) -ldflags "$(LDFLAGS)" -o $(BIN)-$(NB_GOOS) $(SRC)
	@echo "built ./$(BIN)-$(NB_GOOS) ($(NB_GOOS)/$(NB_GOARCH))"

# build locally and run (for testing the relay on your dev box)
run: build
	./$(BIN)

# full deploy: cross-build for netbsd, copy up, swap binary, restart service.
# stops the service, replaces the binary, starts it again, shows status.
deploy: netbsd
	scp $(BIN)-$(NB_GOOS) $(SSH_USER)@$(HOST):/tmp/$(BIN)
	ssh $(SSH_USER)@$(HOST) '\
	    $(DOAS) /etc/rc.d/$(RC_SERVICE) stop ; \
	    $(DOAS) mv /tmp/$(BIN) $(REMOTE_BIN) ; \
	    $(DOAS) chmod +x $(REMOTE_BIN) ; \
	    $(DOAS) /etc/rc.d/$(RC_SERVICE) start ; \
	    $(DOAS) /etc/rc.d/$(RC_SERVICE) status'
	@echo "deployed to $(HOST) and restarted $(RC_SERVICE)"

# restart the remote service without rebuilding/copying
restart:
	ssh $(SSH_USER)@$(HOST) '$(DOAS) /etc/rc.d/$(RC_SERVICE) restart'

# tail the remote relay log
logs:
	ssh $(SSH_USER)@$(HOST) 'tail -f /var/log/milna.log'

fmt:
	gofmt -w $(SRC)

vet:
	go vet $(SRC)

clean:
	rm -f $(BIN) $(BIN)-$(NB_GOOS)
	@echo "cleaned"
