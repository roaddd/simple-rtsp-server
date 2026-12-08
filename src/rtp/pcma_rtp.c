#include "rtp.h"
int rtpSendPCMAFrame(socket_t fd, struct rtp_tcp_header *tcp_header, struct RtpPacket *rtp_packet, char *data, int size, uint32_t rtp_timestamp, int channels, int profile, int sig, char *client_ip, int client_rtp_port, struct RtcpPacketInfo *rtcp_info)
{
    /* UDP 模式没有 interleaved header 预发送，ret 必须先归零。 */
    int ret = 0;
    int send_bytes = 0;
    if(tcp_header != NULL && sig != -1){ // tcp
        tcp_header->magic = '$';
        tcp_header->rtp_len16 = (uint16_t)RTP_HEADER_SIZE + (uint16_t)size;

        tcp_header->rtp_len16 = htons(tcp_header->rtp_len16);
        tcp_header->channel = sig;
        ret = sendWithTimeout(fd, (const char*)tcp_header, sizeof(struct rtp_tcp_header), 0);
        if(ret <= 0){
            return -1;
        }
    }
    else if(client_ip != NULL && client_rtp_port != -1){ // udp
    }
    else{
        printf("parameter error\n");
        return -1;
    }
    rtp_packet->rtpHeader.timestamp = rtp_timestamp;
    if(rtcp_info != NULL){
        rtcp_info->rtp_timestamp = rtp_packet->rtpHeader.timestamp;
        rtcp_info->packet_count = 1;
        rtcp_info->octet_count = size;
        rtcp_info->ntp_timestamp = getNtpTimestamp64();
        rtcp_info->wallclock_ms = getTimeMs();
    }
    send_bytes += ret;
    rtp_packet->rtpHeader.seq = htons(rtp_packet->rtpHeader.seq);
    rtp_packet->rtpHeader.timestamp = htonl(rtp_packet->rtpHeader.timestamp);
    rtp_packet->rtpHeader.ssrc = htonl(rtp_packet->rtpHeader.ssrc);
    rtp_packet->rtpHeader.marker = 1;
    /* PCMA RTP payload（RFC 3551 4.5.14）：RTP 固定头后直接是
     * 8-bit G.711 A-law 样本序列，无额外 AU header 或长度字段。
     *      | RTP header (12 B) | A-law sample 0 | sample 1 | ... |
     */
    memcpy(rtp_packet->payload, data, size);
    if(tcp_header != NULL && sig != -1){ // tcp
        ret = sendWithTimeout(fd, (const char*)rtp_packet, RTP_HEADER_SIZE + size, 0);
    }
    else if(client_ip != NULL && client_rtp_port != -1){ // udp
        ret = sendUDP(fd, (const char*)rtp_packet, RTP_HEADER_SIZE + size, client_ip, client_rtp_port, 0);
    }
    if(ret <= 0){
        return -1;
    }
    send_bytes += ret;
    rtp_packet->rtpHeader.seq = ntohs(rtp_packet->rtpHeader.seq);
    rtp_packet->rtpHeader.timestamp = ntohl(rtp_packet->rtpHeader.timestamp);
    rtp_packet->rtpHeader.ssrc = ntohl(rtp_packet->rtpHeader.ssrc);

    rtp_packet->rtpHeader.seq++;
    return send_bytes;
}
