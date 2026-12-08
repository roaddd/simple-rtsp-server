#include "rtp.h"
int rtpSendH265Frame(socket_t sd, struct rtp_tcp_header *tcp_header, struct RtpPacket *rtp_packet, uint8_t *frame, uint32_t frame_size, uint32_t rtp_timestamp, int sig_0, char *client_ip, int client_rtp_port, struct RtcpPacketInfo *rtcp_info, RtpPacer *pacer)
{
    uint8_t nalu_type;
    int send_bytes = 0;
    int ret;

    if(frame == NULL){
        return -1;
    }

    /* HEVC NALU 头前 2 字节（RFC 7798 1.1.4）：
     *  byte 0: | F(1) | nal_unit_type(6) | nuh_layer_id[5](1) |
     *  byte 1: | nuh_layer_id[4:0](5)    | nuh_temporal_id_plus1(3) |
     * nal_unit_type 从首字节的 0x7e 掩码提取。
     */
    nalu_type = (frame[0] & 0x7E) >> 1;
    rtp_packet->rtpHeader.marker = 0;
    memset(rtp_packet->payload, 0, PTK_RTP_TCP_MAX + 3);

    rtp_packet->rtpHeader.timestamp = rtp_timestamp;
    if(rtcp_info != NULL){
        rtcp_info->rtp_timestamp = rtp_packet->rtpHeader.timestamp;
        rtcp_info->packet_count = 0;
        rtcp_info->octet_count = 0;
        rtcp_info->ntp_timestamp = getNtpTimestamp64();
        rtcp_info->wallclock_ms = getTimeMs();
    }
    if(tcp_header != NULL){
        tcp_header->magic = '$';
        tcp_header->rtp_len16 = 0;
    }


    if(frame_size <= PTK_RTP_TCP_MAX){ // nalu长度小于最大包场：单一NALU单元模式
        rtp_packet->rtpHeader.marker = 1;
        /* 视频 RTP pacer 暂停使用；恢复时去掉各发送点的 #if 0。 */
#if 0
        uint32_t packet_bytes = RTP_HEADER_SIZE + frame_size;
        if(tcp_header != NULL && sig_0 != -1){
            packet_bytes += (uint32_t)sizeof(struct rtp_tcp_header);
        }
        /* RTP 包级 pacer 在真正写 socket 前等待，削平大帧发送突发。 */
        rtpPacerBeforeSend(pacer, packet_bytes);
#endif
        if(tcp_header != NULL && sig_0 != -1){ // rtp over tcp
            tcp_header->rtp_len16 = (uint16_t)RTP_HEADER_SIZE + (uint16_t)frame_size;
            tcp_header->rtp_len16 = htons(tcp_header->rtp_len16);
            tcp_header->channel = sig_0;
            ret = sendWithTimeout(sd, (const char*)tcp_header, sizeof(struct rtp_tcp_header), 0);
            if(ret <= 0){
                return -1;
            }
            tcp_header->rtp_len16 = ntohs(tcp_header->rtp_len16);
        }

        rtp_packet->rtpHeader.seq = htons(rtp_packet->rtpHeader.seq);
        rtp_packet->rtpHeader.timestamp = htonl(rtp_packet->rtpHeader.timestamp);
        rtp_packet->rtpHeader.ssrc = htonl(rtp_packet->rtpHeader.ssrc);
        memcpy(rtp_packet->payload, frame, frame_size);

        if(tcp_header != NULL && sig_0 != -1){ // rtp over tcp
            ret = sendWithTimeout(sd, (const char*)rtp_packet, RTP_HEADER_SIZE + frame_size, 0);
        }
        else if(client_rtp_port != -1 && client_ip != NULL){ // rtp over udp
            ret = sendUDP(sd, (const char*)rtp_packet, RTP_HEADER_SIZE + frame_size, client_ip, client_rtp_port, 0);
        }
        else{
            printf("parameter error\n");
            return -1;
        }
        if(ret <= 0){
            return -1;
        }
        rtp_packet->rtpHeader.seq = ntohs(rtp_packet->rtpHeader.seq);
        rtp_packet->rtpHeader.timestamp = ntohl(rtp_packet->rtpHeader.timestamp);
        rtp_packet->rtpHeader.ssrc = ntohl(rtp_packet->rtpHeader.ssrc);

        rtp_packet->rtpHeader.seq++;
        send_bytes += ret;
        if(rtcp_info != NULL){
            rtcp_info->packet_count = 1;
            rtcp_info->octet_count = frame_size;
        }
    }
    else{ // nalu长度大于最大包长：分片模式
        int pktNum = frame_size / PTK_RTP_TCP_MAX;        // 有几个完整的包
        int remainPktSize = frame_size % PTK_RTP_TCP_MAX; // 剩余不完整包的大小
        int i, pos = 2;

        for(i = 0; i < pktNum; i++){
            memset(rtp_packet->payload, 0, PTK_RTP_TCP_MAX + 3);
            rtp_packet->rtpHeader.marker = 0;
            /* RFC 7798 FU payload：前 2 字节是 Type=49 的 HEVC NALU 头，
             * 第 3 字节是 FU header，其后才是原 NALU 第 3 字节起的数据。
             *  +0: | F(1) | Type=49(6) | nuh_layer_id[5](1) |
             *  +1: | nuh_layer_id[4:0](5) | nuh_temporal_id_plus1(3) |
             *  +2: | S(1) | E(1) | FuType(6) |
             * S/E 分别标记首、末分片，FuType 是原 nal_unit_type。
             */
            rtp_packet->payload[0] = (frame[0] & 0x81) | (49 << 1);
            rtp_packet->payload[1] = frame[1];
            rtp_packet->payload[2] = nalu_type;

            if(i == 0){ // 第一包数据
                rtp_packet->payload[2] |= 0x80; // start
            }
            else if(remainPktSize == 0 && i == pktNum - 1){ // 最后一包数据
                rtp_packet->payload[2] |= 0x40; // end
                rtp_packet->rtpHeader.marker = 1;
            }

#if 0
            uint32_t packet_bytes = RTP_HEADER_SIZE + PTK_RTP_TCP_MAX + 3;
            if(tcp_header != NULL && sig_0 != -1){
                packet_bytes += (uint32_t)sizeof(struct rtp_tcp_header);
            }
            /* 每个 FU 分片都是独立 RTP 包，需要逐包 pacing。 */
            rtpPacerBeforeSend(pacer, packet_bytes);
#endif
            if(tcp_header != NULL && sig_0 != -1){
                tcp_header->rtp_len16 = (uint16_t)RTP_HEADER_SIZE + (uint16_t)PTK_RTP_TCP_MAX + 3; // 多三个字节的FU indicator、FU header和FU payload
                tcp_header->rtp_len16 = htons(tcp_header->rtp_len16);
                tcp_header->channel = sig_0;
                ret = sendWithTimeout(sd, (const char*)tcp_header, sizeof(struct rtp_tcp_header), 0);
                if(ret <= 0){
                    return -1;
                }
                tcp_header->rtp_len16 = ntohs(tcp_header->rtp_len16);
            }

            memcpy(rtp_packet->payload + 3, frame + pos, PTK_RTP_TCP_MAX);
            rtp_packet->rtpHeader.seq = htons(rtp_packet->rtpHeader.seq);
            rtp_packet->rtpHeader.timestamp = htonl(rtp_packet->rtpHeader.timestamp);
            rtp_packet->rtpHeader.ssrc = htonl(rtp_packet->rtpHeader.ssrc);

#if 0
            packet_bytes = RTP_HEADER_SIZE + remainPktSize + 3;
            if(tcp_header != NULL && sig_0 != -1){
                packet_bytes += (uint32_t)sizeof(struct rtp_tcp_header);
            }
            /* 剩余尾包同样参与 pacing，保证整帧分片节奏连续。 */
            rtpPacerBeforeSend(pacer, packet_bytes);
#endif
            if(tcp_header != NULL && sig_0 != -1){
                ret = sendWithTimeout(sd, (const char*)rtp_packet, RTP_HEADER_SIZE + PTK_RTP_TCP_MAX + 3, 0);
            }
            else if(client_rtp_port != -1 && client_ip != NULL){
                ret = sendUDP(sd, (const char*)rtp_packet, RTP_HEADER_SIZE + PTK_RTP_TCP_MAX + 3, client_ip, client_rtp_port, 0);
            }
            else{
                printf("parameter error\n");
                return -1;
            }
            if(ret <= 0){
                return -1;
            }

            rtp_packet->rtpHeader.seq = ntohs(rtp_packet->rtpHeader.seq);
            rtp_packet->rtpHeader.timestamp = ntohl(rtp_packet->rtpHeader.timestamp);
            rtp_packet->rtpHeader.ssrc = ntohl(rtp_packet->rtpHeader.ssrc);

            rtp_packet->rtpHeader.seq++;
            send_bytes += ret;
            pos += PTK_RTP_TCP_MAX;
            if(rtcp_info != NULL){
                rtcp_info->packet_count++;
                rtcp_info->octet_count += PTK_RTP_TCP_MAX + 3;
            }
        }

        if(remainPktSize > 0){
            memset(rtp_packet->payload, 0, PTK_RTP_TCP_MAX + 3);
            rtp_packet->payload[0] = (frame[0] & 0x81) | (49 << 1);
            rtp_packet->payload[1] = frame[1];
            rtp_packet->payload[2] = nalu_type;
            rtp_packet->payload[2] |= 0x40; // end
            rtp_packet->rtpHeader.marker = 1;

#if 0
            uint32_t packet_bytes = RTP_HEADER_SIZE + remainPktSize + 3;
            if(tcp_header != NULL && sig_0 != -1){
                packet_bytes += (uint32_t)sizeof(struct rtp_tcp_header);
            }
            /* 剩余尾包同样参与 pacing，保证整帧分片节奏连续。 */
            rtpPacerBeforeSend(pacer, packet_bytes);
#endif
            if(tcp_header != NULL && sig_0 != -1){
                tcp_header->rtp_len16 = (uint16_t)RTP_HEADER_SIZE + (uint16_t)remainPktSize + 3;
                tcp_header->rtp_len16 = htons(tcp_header->rtp_len16);
                tcp_header->channel = sig_0;
                ret = sendWithTimeout(sd, (const char*)tcp_header, sizeof(struct rtp_tcp_header), 0);
                if(ret <= 0){
                    return -1;
                }
                tcp_header->rtp_len16 = ntohs(tcp_header->rtp_len16);
            }
            rtp_packet->rtpHeader.seq = htons(rtp_packet->rtpHeader.seq);
            rtp_packet->rtpHeader.timestamp = htonl(rtp_packet->rtpHeader.timestamp);
            rtp_packet->rtpHeader.ssrc = htonl(rtp_packet->rtpHeader.ssrc);
            memcpy(rtp_packet->payload + 3, frame + pos, remainPktSize);

            if(tcp_header != NULL && sig_0 != -1){
                ret = sendWithTimeout(sd, (const char*)rtp_packet, RTP_HEADER_SIZE + remainPktSize + 3, 0);
            }
            else if(client_rtp_port != -1 && client_ip != NULL){
                ret = sendUDP(sd, (const char*)rtp_packet, RTP_HEADER_SIZE + remainPktSize + 3, client_ip, client_rtp_port, 0);
            }
            else{
                printf("parameter error\n");
                return -1;
            }
            if(ret <= 0){
                return -1;
            }

            rtp_packet->rtpHeader.seq = ntohs(rtp_packet->rtpHeader.seq);
            rtp_packet->rtpHeader.timestamp = ntohl(rtp_packet->rtpHeader.timestamp);
            rtp_packet->rtpHeader.ssrc = ntohl(rtp_packet->rtpHeader.ssrc);

            rtp_packet->rtpHeader.seq++;
            send_bytes += ret;
            if(rtcp_info != NULL){
                rtcp_info->packet_count++;
                rtcp_info->octet_count += remainPktSize + 3;
            }
        }
    }
    return send_bytes;
}
