#include <iostream>
#include <thread>
#include <mutex>
#include <vector>
#include <cstring>
#include <cstdint>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

constexpr int PORT_SOURCE = 47010;
constexpr int PORT_RELAY_UPLINK = 47001;
constexpr int PORT_FEEDBACK = 47004;
constexpr int PAYLOAD_SIZE = 160;
constexpr int BUFFER_SIZE = 256;

struct Frame {
    uint32_t seq;
    uint8_t payload[PAYLOAD_SIZE];
    bool valid = false;
};

Frame tx_buffer[BUFFER_SIZE];
std::mutex buffer_mutex;

int out_fd = -1;
struct sockaddr_in relay_addr;

void handle_nacks() {
    int feedback_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (feedback_fd < 0) {
        perror("feedback socket");
        return;
    }

    struct sockaddr_in feedback_addr{};
    feedback_addr.sin_family = AF_INET;
    feedback_addr.sin_port = htons(PORT_FEEDBACK);
    feedback_addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    int opt = 1;
    setsockopt(feedback_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (bind(feedback_fd, (struct sockaddr*)&feedback_addr, sizeof(feedback_addr)) < 0) {
        perror("bind 47004");
        close(feedback_fd);
        return;
    }

    uint8_t nack_buf[4];
    while (true) {
        ssize_t n = recvfrom(feedback_fd, nack_buf, sizeof(nack_buf), 0, nullptr, nullptr);
        if (n < 4) continue;

        uint32_t nack_seq;
        std::memcpy(&nack_seq, nack_buf, 4);
        nack_seq = ntohl(nack_seq);

        // Retrieve from circular buffer and retransmit
        std::lock_guard<std::mutex> lock(buffer_mutex);
        int idx = nack_seq % BUFFER_SIZE;
        if (tx_buffer[idx].valid && tx_buffer[idx].seq == nack_seq) {
            // Prepare media packet
            uint8_t tx_pkt[4 + PAYLOAD_SIZE];
            uint32_t net_seq = htonl(nack_seq); // MSB = 0
            std::memcpy(tx_pkt, &net_seq, 4);
            std::memcpy(tx_pkt + 4, tx_buffer[idx].payload, PAYLOAD_SIZE);

            sendto(out_fd, tx_pkt, sizeof(tx_pkt), 0, (struct sockaddr*)&relay_addr, sizeof(relay_addr));
        }
    }
    close(feedback_fd);
}

int main() {
    // Setup input socket from harness source
    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (in_fd < 0) {
        perror("source socket");
        return 1;
    }

    struct sockaddr_in in_addr{};
    in_addr.sin_family = AF_INET;
    in_addr.sin_port = htons(PORT_SOURCE);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    int opt = 1;
    setsockopt(in_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (bind(in_fd, (struct sockaddr*)&in_addr, sizeof(in_addr)) < 0) {
        perror("bind 47010");
        return 1;
    }

    // Setup output socket to relay
    out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (out_fd < 0) {
        perror("relay output socket");
        return 1;
    }

    std::memset(&relay_addr, 0, sizeof(relay_addr));
    relay_addr.sin_family = AF_INET;
    relay_addr.sin_port = htons(PORT_RELAY_UPLINK);
    relay_addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    // Start feedback handling thread
    std::thread nack_thread(handle_nacks);
    nack_thread.detach();

    uint8_t rx_buf[2048];
    while (true) {
        ssize_t n = recvfrom(in_fd, rx_buf, sizeof(rx_buf), 0, nullptr, nullptr);
        if (n < 4 + PAYLOAD_SIZE) continue;

        uint32_t seq;
        std::memcpy(&seq, rx_buf, 4);
        seq = ntohl(seq);

        // Store in circular buffer
        {
            std::lock_guard<std::mutex> lock(buffer_mutex);
            int idx = seq % BUFFER_SIZE;
            tx_buffer[idx].seq = seq;
            std::memcpy(tx_buffer[idx].payload, rx_buf + 4, PAYLOAD_SIZE);
            tx_buffer[idx].valid = true;
        }

        // Send Media Packet
        uint8_t tx_pkt[4 + PAYLOAD_SIZE];
        uint32_t net_seq = htonl(seq); // MSB = 0
        std::memcpy(tx_pkt, &net_seq, 4);
        std::memcpy(tx_pkt + 4, rx_buf + 4, PAYLOAD_SIZE);

        sendto(out_fd, tx_pkt, sizeof(tx_pkt), 0, (struct sockaddr*)&relay_addr, sizeof(relay_addr));

        // Group XOR FEC: Group size K=2
        // Group 2k consists of (2k, 2k+1). Send FEC immediately after 2k+1
        if (seq % 2 == 1) {
            std::lock_guard<std::mutex> lock(buffer_mutex);
            uint32_t prev_seq = seq - 1;
            int prev_idx = prev_seq % BUFFER_SIZE;
            int curr_idx = seq % BUFFER_SIZE;

            if (tx_buffer[prev_idx].valid && tx_buffer[prev_idx].seq == prev_seq) {
                // Compute XOR
                uint8_t fec_payload[PAYLOAD_SIZE];
                for (int i = 0; i < PAYLOAD_SIZE; ++i) {
                    fec_payload[i] = tx_buffer[prev_idx].payload[i] ^ tx_buffer[curr_idx].payload[i];
                }

                // Construct FEC Header
                // Bit 31: 1 (FEC)
                // Bits 30-8: fec_seq (23 bits)
                // Bits 7-0: fec_len (8 bits, here = 2)
                uint32_t fec_header = (1U << 31) | ((prev_seq & 0x7FFFFF) << 8) | (2 & 0xFF);
                uint32_t net_fec_header = htonl(fec_header);

                uint8_t fec_pkt[4 + PAYLOAD_SIZE];
                std::memcpy(fec_pkt, &net_fec_header, 4);
                std::memcpy(fec_pkt + 4, fec_payload, PAYLOAD_SIZE);

                sendto(out_fd, fec_pkt, sizeof(fec_pkt), 0, (struct sockaddr*)&relay_addr, sizeof(relay_addr));
            }
        }
    }

    close(in_fd);
    close(out_fd);
    return 0;
}
