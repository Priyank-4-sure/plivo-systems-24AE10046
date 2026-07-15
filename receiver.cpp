#include <iostream>
#include <thread>
#include <mutex>
#include <vector>
#include <unordered_map>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <chrono>

constexpr int PORT_MEDIA_IN = 47002;
constexpr int PORT_FEEDBACK_OUT = 47003;
constexpr int PORT_PLAYER = 47020;
constexpr int PAYLOAD_SIZE = 160;

struct RxFrame {
    bool present = false;
    bool played = false;
    uint8_t payload[PAYLOAD_SIZE];
};

struct PendingNack {
    uint32_t seq;
    double last_sent_time;
};

std::vector<RxFrame> rx_buffer;
std::unordered_map<uint32_t, std::vector<uint8_t>> fec_buffer; // key: fec_seq (base of group)
std::vector<PendingNack> pending_nacks;
std::mutex buffer_mutex;

int feedback_fd = -1;
struct sockaddr_in feedback_dest;
int player_fd = -1;
struct sockaddr_in player_addr;

uint32_t max_received_seq = 0;
bool has_received_any = false;

double get_now() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration<double>(now).count();
}

void nack_loop(double t0, double delay_ms) {
    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        double now = get_now();

        std::lock_guard<std::mutex> lock(buffer_mutex);

        auto it = pending_nacks.begin();
        while (it != pending_nacks.end()) {
            uint32_t seq = it->seq;

            // If already present/played, remove from list
            if (seq < rx_buffer.size() && rx_buffer[seq].present) {
                it = pending_nacks.erase(it);
                continue;
            }

            double deadline = t0 + (delay_ms / 1000.0) + seq * 0.020;
            if (now > deadline) {
                // Too late to play, discard
                it = pending_nacks.erase(it);
                continue;
            }

            // Retransmission timeout (NACK retry every 30ms)
            if (now - it->last_sent_time > 0.030) {
                uint32_t net_seq = htonl(seq);
                sendto(feedback_fd, &net_seq, 4, 0, (struct sockaddr*)&feedback_dest, sizeof(feedback_dest));
                it->last_sent_time = now;
            }
            ++it;
        }
    }
}

void try_reconstruct(uint32_t fec_base, const std::vector<uint8_t>& fec_payload) {
    uint32_t seq0 = fec_base;
    uint32_t seq1 = fec_base + 1;

    if (seq1 >= rx_buffer.size()) {
        rx_buffer.resize(seq1 + 100);
    }

    bool has0 = rx_buffer[seq0].present;
    bool has1 = rx_buffer[seq1].present;

    if (has0 && !has1) {
        // Reconstruct seq1
        for (int i = 0; i < PAYLOAD_SIZE; ++i) {
            rx_buffer[seq1].payload[i] = rx_buffer[seq0].payload[i] ^ fec_payload[i];
        }
        rx_buffer[seq1].present = true;

        if (!rx_buffer[seq1].played) {
            uint8_t tx_pkt[4 + PAYLOAD_SIZE];
            uint32_t net_seq = htonl(seq1);
            std::memcpy(tx_pkt, &net_seq, 4);
            std::memcpy(tx_pkt + 4, rx_buffer[seq1].payload, PAYLOAD_SIZE);
            sendto(player_fd, tx_pkt, sizeof(tx_pkt), 0, (struct sockaddr*)&player_addr, sizeof(player_addr));
            rx_buffer[seq1].played = true;
        }
    } else if (!has0 && has1) {
        // Reconstruct seq0
        for (int i = 0; i < PAYLOAD_SIZE; ++i) {
            rx_buffer[seq0].payload[i] = rx_buffer[seq1].payload[i] ^ fec_payload[i];
        }
        rx_buffer[seq0].present = true;

        if (!rx_buffer[seq0].played) {
            uint8_t tx_pkt[4 + PAYLOAD_SIZE];
            uint32_t net_seq = htonl(seq0);
            std::memcpy(tx_pkt, &net_seq, 4);
            std::memcpy(tx_pkt + 4, rx_buffer[seq0].payload, PAYLOAD_SIZE);
            sendto(player_fd, tx_pkt, sizeof(tx_pkt), 0, (struct sockaddr*)&player_addr, sizeof(player_addr));
            rx_buffer[seq0].played = true;
        }
    } else if (!has0 && !has1) {
        // Both packets are missing! NACK both immediately to save 20ms detection delay
        for (uint32_t seq : {seq0, seq1}) {
            bool already_pending = false;
            for (const auto& pn : pending_nacks) {
                if (pn.seq == seq) {
                    already_pending = true;
                    break;
                }
            }
            if (!already_pending) {
                uint32_t net_seq = htonl(seq);
                sendto(feedback_fd, &net_seq, 4, 0, (struct sockaddr*)&feedback_dest, sizeof(feedback_dest));
                pending_nacks.push_back({seq, get_now()});
            }
        }
    }
}

int main() {
    // Read environments
    const char* t0_str = std::getenv("T0");
    const char* delay_str = std::getenv("DELAY_MS");
    double t0 = t0_str ? std::stod(t0_str) : 0.0;
    double delay_ms = delay_str ? std::stod(delay_str) : 60.0;

    // Media receiver socket
    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (in_fd < 0) {
        perror("media socket");
        return 1;
    }

    struct sockaddr_in in_addr{};
    in_addr.sin_family = AF_INET;
    in_addr.sin_port = htons(PORT_MEDIA_IN);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    int opt = 1;
    setsockopt(in_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (bind(in_fd, (struct sockaddr*)&in_addr, sizeof(in_addr)) < 0) {
        perror("bind 47002");
        return 1;
    }

    // Player socket
    player_fd = socket(AF_INET, SOCK_DGRAM, 0);
    std::memset(&player_addr, 0, sizeof(player_addr));
    player_addr.sin_family = AF_INET;
    player_addr.sin_port = htons(PORT_PLAYER);
    player_addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    // Feedback socket
    feedback_fd = socket(AF_INET, SOCK_DGRAM, 0);
    std::memset(&feedback_dest, 0, sizeof(feedback_dest));
    feedback_dest.sin_family = AF_INET;
    feedback_dest.sin_port = htons(PORT_FEEDBACK_OUT);
    feedback_dest.sin_addr.s_addr = inet_addr("127.0.0.1");

    // Start NACK thread
    std::thread nack_thread(nack_loop, t0, delay_ms);
    nack_thread.detach();

    uint8_t rx_buf[2048];
    while (true) {
        ssize_t n = recvfrom(in_fd, rx_buf, sizeof(rx_buf), 0, nullptr, nullptr);
        if (n < 4 + PAYLOAD_SIZE) continue;

        uint32_t header;
        std::memcpy(&header, rx_buf, 4);
        header = ntohl(header);

        if (header & (1U << 31)) {
            // FEC packet
            uint32_t fec_seq = (header >> 8) & 0x7FFFFF;
            uint8_t fec_len = header & 0xFF;

            std::vector<uint8_t> fec_payload(PAYLOAD_SIZE);
            std::memcpy(fec_payload.data(), rx_buf + 4, PAYLOAD_SIZE);

            std::lock_guard<std::mutex> lock(buffer_mutex);
            fec_buffer[fec_seq] = fec_payload;

            if (fec_len == 2) {
                try_reconstruct(fec_seq, fec_payload);
            }
        } else {
            // Media packet
            uint32_t seq = header;

            std::lock_guard<std::mutex> lock(buffer_mutex);

            if (seq >= rx_buffer.size()) {
                rx_buffer.resize(seq + 100);
            }

            if (!rx_buffer[seq].present) {
                rx_buffer[seq].present = true;
                std::memcpy(rx_buffer[seq].payload, rx_buf + 4, PAYLOAD_SIZE);

                // Play immediately if not played
                if (!rx_buffer[seq].played) {
                    uint8_t tx_pkt[4 + PAYLOAD_SIZE];
                    uint32_t net_seq = htonl(seq);
                    std::memcpy(tx_pkt, &net_seq, 4);
                    std::memcpy(tx_pkt + 4, rx_buffer[seq].payload, PAYLOAD_SIZE);
                    sendto(player_fd, tx_pkt, sizeof(tx_pkt), 0, (struct sockaddr*)&player_addr, sizeof(player_addr));
                    rx_buffer[seq].played = true;
                }

                // Detect gaps and request NACKs immediately
                if (!has_received_any) {
                    max_received_seq = seq;
                    has_received_any = true;
                } else if (seq > max_received_seq) {
                    for (uint32_t j = max_received_seq + 1; j < seq; ++j) {
                        if (j >= rx_buffer.size() || !rx_buffer[j].present) {
                            // Check if already in pending_nacks
                            bool already_pending = false;
                            for (const auto& pn : pending_nacks) {
                                if (pn.seq == j) {
                                    already_pending = true;
                                    break;
                                }
                            }
                            if (!already_pending) {
                                // Send NACK immediately
                                uint32_t net_seq = htonl(j);
                                sendto(feedback_fd, &net_seq, 4, 0, (struct sockaddr*)&feedback_dest, sizeof(feedback_dest));
                                pending_nacks.push_back({j, get_now()});
                            }
                        }
                    }
                    max_received_seq = seq;
                }

                // Try to reconstruct other in the group if we have FEC
                uint32_t fec_base = (seq / 2) * 2;
                auto fec_it = fec_buffer.find(fec_base);
                if (fec_it != fec_buffer.end()) {
                    try_reconstruct(fec_base, fec_it->second);
                }
            }
        }
    }

    close(in_fd);
    close(player_fd);
    close(feedback_fd);
    return 0;
}
