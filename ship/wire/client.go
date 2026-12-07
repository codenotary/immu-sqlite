// SPDX-License-Identifier: AGPL-3.0-only

package wire

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"os"

	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials"
	"google.golang.org/grpc/credentials/insecure"
	"google.golang.org/grpc/metadata"
)

const service = "/immudb.schema.ImmuService/"

// rawCodec passes already-encoded protobuf bytes through gRPC unchanged.
// Its name is "proto", so the content type is application/grpc+proto, as
// for a generated client.
type rawCodec struct{}

func (rawCodec) Name() string { return "proto" }

func (rawCodec) Marshal(v any) ([]byte, error) {
	switch m := v.(type) {
	case []byte:
		return m, nil
	case *[]byte:
		return *m, nil
	}
	return nil, fmt.Errorf("wire: cannot marshal %T", v)
}

func (rawCodec) Unmarshal(data []byte, v any) error {
	p, ok := v.(*[]byte)
	if !ok {
		return fmt.Errorf("wire: cannot unmarshal into %T", v)
	}
	*p = append((*p)[:0], data...)
	return nil
}

// Client is one gRPC connection with one immudb session on one database.
type Client struct {
	cc        *grpc.ClientConn
	sessionID string
}

// Dial connects to addr (host:port). With useTLS the system roots are used,
// or caFile when given; otherwise the connection is plaintext.
func Dial(addr string, useTLS bool, caFile string) (*Client, error) {
	creds := insecure.NewCredentials()
	if useTLS {
		cfg := &tls.Config{MinVersion: tls.VersionTLS12}
		if caFile != "" {
			pem, err := os.ReadFile(caFile)
			if err != nil {
				return nil, err
			}
			pool := x509.NewCertPool()
			if !pool.AppendCertsFromPEM(pem) {
				return nil, fmt.Errorf("no certificates in %s", caFile)
			}
			cfg.RootCAs = pool
		}
		creds = credentials.NewTLS(cfg)
	}
	cc, err := grpc.NewClient("passthrough:///"+addr,
		grpc.WithTransportCredentials(creds),
		grpc.WithDefaultCallOptions(grpc.ForceCodec(rawCodec{})))
	if err != nil {
		return nil, err
	}
	return &Client{cc: cc}, nil
}

func (c *Client) Close() error { return c.cc.Close() }

func (c *Client) ctx(ctx context.Context, kv ...string) context.Context {
	if c.sessionID != "" {
		kv = append(kv, "sessionid", c.sessionID)
	}
	return metadata.AppendToOutgoingContext(ctx, kv...)
}

func (c *Client) invoke(ctx context.Context, method string, req []byte) ([]byte, error) {
	var resp []byte
	err := c.cc.Invoke(c.ctx(ctx), service+method, req, &resp)
	return resp, err
}

// OpenSession logs in to one database; later calls carry the session id.
func (c *Client) OpenSession(ctx context.Context, user, password []byte, db string) error {
	resp, err := c.invoke(ctx, "OpenSession", (&OpenSessionRequest{Username: user, Password: password, DatabaseName: db}).Marshal())
	if err != nil {
		return err
	}
	var r OpenSessionResponse
	if err := r.Unmarshal(resp); err != nil {
		return err
	}
	if r.SessionID == "" {
		return fmt.Errorf("OpenSession returned no session id")
	}
	c.sessionID = r.SessionID
	return nil
}

func (c *Client) KeepAlive(ctx context.Context) error {
	_, err := c.invoke(ctx, "KeepAlive", nil)
	return err
}

func (c *Client) CloseSession(ctx context.Context) error {
	_, err := c.invoke(ctx, "CloseSession", nil)
	c.sessionID = ""
	return err
}

func (c *Client) CurrentState(ctx context.Context) (*ImmutableState, error) {
	resp, err := c.invoke(ctx, "CurrentState", nil)
	if err != nil {
		return nil, err
	}
	var st ImmutableState
	return &st, st.Unmarshal(resp)
}

func (c *Client) DatabaseSettings(ctx context.Context) (*DatabaseSettingsResponse, error) {
	resp, err := c.invoke(ctx, "GetDatabaseSettingsV2", nil) // DatabaseSettingsRequest has no fields
	if err != nil {
		return nil, err
	}
	var s DatabaseSettingsResponse
	return &s, s.Unmarshal(resp)
}

// ChunkSize is the size of each replicateTx chunk, length prefix included.
const ChunkSize = 64 * 1024

// ReplicateTx sends one exported transaction in one replicateTx call, with
// the server's integrity checks on and waiting for indexing, and returns
// the header the replica committed.
func (c *Client) ReplicateTx(ctx context.Context, export []byte) (*TxHeader, error) {
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	st, err := c.cc.NewStream(c.ctx(ctx, "skip-integrity-check", "false", "wait-for-indexing", "true"),
		&grpc.StreamDesc{StreamName: "replicateTx", ClientStreams: true}, service+"replicateTx")
	if err != nil {
		return nil, err
	}
	for _, part := range Frame(export, ChunkSize) {
		if err := st.SendMsg((&Chunk{Content: part}).Marshal()); err != nil {
			break // the real error comes from RecvMsg
		}
	}
	if err := st.CloseSend(); err != nil {
		return nil, err
	}
	var resp []byte
	if err := st.RecvMsg(&resp); err != nil {
		return nil, err
	}
	var h TxHeader
	return &h, h.Unmarshal(resp)
}
