#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/socket.h>
#include <string.h>
#include <linux/netlink.h>
#include <linux/genetlink.h>
#include <linux/rtnetlink.h>
#include <linux/if_link.h>
#include <linux/if_addr.h>
#include "../userland/netd/src/netlink_socket.c"

static int family_present;
int netd_kobox2_wifi_family(void *reply, size_t capacity, size_t *received)
{
    if (!family_present) return -ENOENT;
    netd_netlink_message_t message;
    struct route_header query = {.sequence = 1};
    struct genlmsghdr generic = {.cmd = CTRL_CMD_NEWFAMILY, .version = 2};
    route_record(&message, GENL_ID_CTRL, &query, 7, &generic, sizeof(generic));
    const uint16_t id = 47;
    route_attribute(&message, CTRL_ATTR_FAMILY_ID, &id, sizeof(id));
    route_attribute(&message, CTRL_ATTR_FAMILY_NAME, "nl80211", sizeof("nl80211"));
    uint32_t length = message.length;
    memcpy(message.data, &length, 4);
    assert(length <= capacity);
    memcpy(reply, message.data, length);
    *received = length;
    return 0;
}

int netd_kobox2_wifi_wiphy(enum netd_wiphy_operation op, void *reply, size_t capacity, size_t *received)
{
    if (op == NETD_WIPHY_CLOSE) { *received = 0; return 0; }
    struct route_header response = {.length = op == NETD_WIPHY_START ? 3000 : 20,
        .type = op == NETD_WIPHY_START ? 47 : NLMSG_DONE, .flags = NLM_F_MULTI, .sequence = 1};
    assert(capacity >= response.length);
    memset(reply, 0, response.length);
    memcpy(reply, &response, sizeof(response));
    *received = response.length;
    return 0;
}

static struct netd_interface_snapshot actual = {.mtu=1500,
    .mac={2,3,4,5,6,7},.carrier=1,.admin_up=1,.has_address=1,
    .address={192,168,4,8},.netmask={255,255,255,0},.broadcast={192,168,4,255},.gateway={192,168,4,1}};
static int attached = 1;
int netd_libuinet_interface_snapshot(struct netd_interface_snapshot *out)
{ *out = actual; return attached; }
static void *vmo_page;
static const char *power_record;
static unsigned sends[256];
static int hungup_fd=-1;
static int bad_watch_rights;
pacha_fd_t pacha_vmo_create(uint64_t bytes, uint64_t rights, uint32_t flags)
{ (void)rights; (void)flags; assert(bytes == PACHA_READINESS_BYTES); return 90; }
void *pacha_mmap(pacha_fd_t fd,uint64_t bytes,uint64_t prot,uint64_t flags,uint64_t offset)
{
    (void)prot; (void)flags; (void)offset;
    if (fd == 111) {
        char *page = calloc(1, bytes);
        strcpy(page, power_record);
        return page;
    }
    return vmo_page = calloc(1,bytes);
}
int pacha_munmap(void *page,uint64_t bytes)
{ assert(bytes==PACHA_READINESS_BYTES);free(page);vmo_page=NULL;return 0; }
int pacha_fd_get_info(pacha_fd_t fd,struct pacha_fd_info *info)
{ (void)fd;*info=(struct pacha_fd_info){.kind=PACHA_FD_KIND_CHANNEL,.rights=PACHA_FD_RIGHT_SEND | (bad_watch_rights?0:PACHA_FD_RIGHT_WAIT|PACHA_FD_RIGHT_POLL|PACHA_FD_RIGHT_CLOSE)};return 0; }
int pacha_fd_close(pacha_fd_t fd) { (void)fd; return 0; }
int pacha_ipc_send(pacha_fd_t fd, const struct pacha_ipc_msg *msg)
{ (void)msg;assert(fd>=16 && fd<256);sends[fd]++;return 0; }
int pacha_service_wait_add(struct pacha_service_wait_set *s,pacha_fd_t fd,uint32_t e)
{ (void)s; (void)fd; (void)e; return 0; }
uint64_t pacha_service_wait_revents(const struct pacha_service_wait_set *s,pacha_fd_t fd)
{ (void)s;return fd==hungup_fd?PACHA_FD_EVENT_HANGUP:0; }
static netd_io_t io;
static size_t received;
static void request(uint64_t handle, unsigned type, unsigned family)
{
    memset(&io,0,sizeof(io));io.handle=handle;io.length=17;
    struct nlmsghdr h={17,type,NLM_F_REQUEST|NLM_F_DUMP,1234,999};
    memcpy(io.data,&h,16);io.data[16]=family;
}
static struct nlmsghdr receive(uint64_t handle)
{
    memset(&io,0,sizeof(io));io.handle=handle;
    assert(netd_netlink_socket_recv(&io,sizeof(io.data),&received)==0);
    struct nlmsghdr h;memcpy(&h,io.data,16);
    assert(h.nlmsg_seq==1234 && h.nlmsg_flags==NLM_F_MULTI);
    unsigned remaining=(unsigned)received, records=0;
    for (struct nlmsghdr *record=(struct nlmsghdr *)io.data;
         NLMSG_OK(record,remaining); record=NLMSG_NEXT(record,remaining)) {
        assert(record->nlmsg_seq==h.nlmsg_seq && record->nlmsg_pid==h.nlmsg_pid);
        assert(record->nlmsg_flags==NLM_F_MULTI);
        if (++records==1 && record->nlmsg_type!=NLMSG_DONE) continue;
        assert(record->nlmsg_type==NLMSG_DONE && record->nlmsg_len==NLMSG_LENGTH(4));
        int32_t status;memcpy(&status,NLMSG_DATA(record),4);assert(status==0);
    }
    assert(remaining==0 && records==(h.nlmsg_type==NLMSG_DONE?1:2));
    return h;
}
static void attribute(unsigned type,const void *expected,size_t size,unsigned fixed)
{
    size_t at=16+fixed;
    uint32_t record_length;memcpy(&record_length,io.data,4);
    while(at<record_length) {
        struct rtattr a;memcpy(&a,io.data+at,4);
        assert(a.rta_len>=4 && at+a.rta_len<=record_length);
        if(a.rta_type==type) {
            assert(a.rta_len==size+4 && !memcmp(io.data+at+4,expected,size));return;
        }
        at+=RTA_ALIGN(a.rta_len);
    }
    assert(!"missing attribute");
}
static void generic_controller(void)
{
    uint64_t handle;
    assert(netd_netlink_socket_open(NETD_SOCK_RAW, NETLINK_GENERIC, 21, &handle) == 0);
    netd_netlink_bind_t membership = {.handle = handle, .operation = NETD_NETLINK_JOIN_GROUP,
        .group_number = GENL_ID_CTRL};
    assert(netd_netlink_socket_bind(&membership) == 0 && membership.groups == 0x8000);
    membership.group_number = 33;
    assert(netd_netlink_socket_bind(&membership) == -EINVAL);
    netd_io_t query = {.handle = handle, .length = 32};
    struct nlmsghdr header = {.nlmsg_len = 32, .nlmsg_type = GENL_ID_CTRL,
        .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK, .nlmsg_seq = 17};
    struct genlmsghdr gen = {.cmd = CTRL_CMD_GETFAMILY};
    struct nlattr attr = {.nla_len = 11, .nla_type = CTRL_ATTR_FAMILY_NAME};
    memcpy(query.data, &header, sizeof(header));
    memcpy(query.data + 16, &gen, sizeof(gen));
    memcpy(query.data + 20, &attr, sizeof(attr));
    memcpy(query.data + 24, "nlctrl", 7);
    for (int unknown = 0; unknown <= 1; ++unknown) {
        size_t sent;
        assert(netd_netlink_socket_send(&query, &sent) == 0 && sent == query.length);
        io.handle = handle;
        io.flags = 0;
        assert(netd_netlink_socket_recv(&io, sizeof(io.data), &received) == 0);
        unsigned remaining = (unsigned)received;
        struct nlmsghdr *reply = (void *)io.data;
        assert(NLMSG_OK(reply, remaining) && reply->nlmsg_seq == 17 && reply->nlmsg_pid);
        if (!unknown) {
            assert(reply->nlmsg_type == GENL_ID_CTRL);
            assert(((struct genlmsghdr *)NLMSG_DATA(reply))->cmd == CTRL_CMD_NEWFAMILY);
            attribute(CTRL_ATTR_FAMILY_NAME, "nlctrl", 7, GENL_HDRLEN);
            assert(remaining == NLMSG_ALIGN(reply->nlmsg_len));
            io.flags = 0;
            assert(netd_netlink_socket_recv(&io, sizeof(io.data), &received) == 0);
            remaining = (unsigned)received;
            reply = (void *)io.data;
        }
        assert(NLMSG_OK(reply, remaining) && reply->nlmsg_type == NLMSG_ERROR);
        struct nlmsgerr err;
        memcpy(&err, NLMSG_DATA(reply), sizeof(err));
        assert(err.error == (unknown ? -ENOENT : 0) && err.msg.nlmsg_seq == 17);
        assert(remaining == NLMSG_ALIGN(reply->nlmsg_len));
        memcpy(query.data + 24, "absent", 7);
    }
    header.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    header.nlmsg_len = query.length = 20;
    memcpy(query.data, &header, sizeof(header));
    for (family_present = 0; family_present <= 1; ++family_present) {
        size_t sent;
        assert(netd_netlink_socket_send(&query, &sent) == 0 && sent == 20);
        io.flags = 0;
        assert(netd_netlink_socket_recv(&io, sizeof(io.data), &received) == 0);
        unsigned remaining = (unsigned)received, count = 0;
        struct nlmsghdr *reply = (void *)io.data;
        while (NLMSG_OK(reply, remaining)) {
            assert(reply->nlmsg_seq == 17 && reply->nlmsg_flags == NLM_F_MULTI);
            if (reply->nlmsg_type == NLMSG_DONE) break;
            assert(reply->nlmsg_type == GENL_ID_CTRL);
            count++;
            reply = NLMSG_NEXT(reply, remaining);
        }
        assert(remaining == 20 && reply->nlmsg_type == NLMSG_DONE);
        assert(count == 1u + (unsigned)family_present);
    }
    header.nlmsg_type = 47;
    memcpy(query.data, &header, sizeof(header));
    query.data[16] = 1;
    size_t sent;
    assert(netd_netlink_socket_send(&query, &sent) == 0 && sent == 20);
    io.flags = MSG_PEEK | MSG_TRUNC;
    assert(netd_netlink_socket_recv(&io, 1, &received) == 0 && received == 3000);
    io.flags = 0;
    assert(netd_netlink_socket_recv(&io, sizeof(io.data), &received) == 0 && received == 3000);
    memcpy(&header, io.data, sizeof(header));
    assert(header.nlmsg_type == 47 && header.nlmsg_seq == 17 && header.nlmsg_pid);
    io.flags = 0;
    assert(netd_netlink_socket_recv(&io, sizeof(io.data), &received) == 0 && received == 20);
    memcpy(&header, io.data, sizeof(header));
    assert(header.nlmsg_type == NLMSG_DONE && !find_socket(handle)->queue_len);
    assert(find_socket(handle)->groups == 0x8000);
    membership.group_number = GENL_ID_CTRL;
    membership.operation = NETD_NETLINK_LEAVE_GROUP;
    assert(netd_netlink_socket_bind(&membership) == 0 && !membership.groups);
    assert(netd_netlink_socket_close(handle) == 0);
}

int main(void)
{
    generic_controller();
    uint64_t a,b,u;size_t sent;
    assert(netd_netlink_socket_open(NETD_SOCK_RAW,0,16,&a)==0);
    assert(netd_netlink_socket_open(NETD_SOCK_DGRAM,0,17,&b)==0);
    assert(netd_netlink_socket_open(NETD_SOCK_DGRAM,15,18,&u)==0);
    uint32_t revents; int32_t error;
    assert(netd_netlink_socket_poll(a,NETD_POLLOUT,&revents,&error)==0 && revents==NETD_POLLOUT);
    netd_netlink_bind_t ba={.handle=a,.pid=42,.groups=1},bb={.handle=b,.pid=42},
        bu={.handle=u,.pid=42,.groups=1};
    assert(netd_netlink_socket_bind(&ba)==0);
    assert(netd_netlink_socket_bind(&bb)==-98);bb.pid=0;
    assert(netd_netlink_socket_bind(&bb)==0 && bb.pid && bb.pid!=42);
    assert(netd_netlink_socket_bind(&bu)==0);
    /* NM raises an already attached device, then queries exactly that index. */
    request(a,RTM_NEWLINK,0);
    struct nlmsghdr update = {NLMSG_LENGTH(sizeof(struct ifinfomsg)), RTM_NEWLINK,
        NLM_F_REQUEST | NLM_F_ACK,1234,42};
    struct ifinfomsg update_link = {.ifi_index=1,.ifi_flags=1,.ifi_change=1};
    io.length=update.nlmsg_len;
    memcpy(io.data,&update,sizeof(update));
    memcpy(io.data+sizeof(update),&update_link,sizeof(update_link));
    assert(!netd_netlink_socket_send(&io,&sent));
    assert(!netd_netlink_socket_recv(&io,sizeof(io.data),&received));
    struct nlmsgerr ack;
    memcpy(&ack,io.data+NLMSG_HDRLEN,sizeof(ack));
    assert(!ack.error && ack.msg.nlmsg_type==RTM_NEWLINK);
    update.nlmsg_type=RTM_GETLINK;
    update_link.ifi_flags=0;update_link.ifi_change=0;
    io.flags=0;io.handle=a;io.length=update.nlmsg_len;
    memcpy(io.data,&update,sizeof(update));
    memcpy(io.data+sizeof(update),&update_link,sizeof(update_link));
    assert(!netd_netlink_socket_send(&io,&sent));
    assert(!netd_netlink_socket_recv(&io,sizeof(io.data),&received));
    memcpy(&update,io.data,sizeof(update));
    assert(update.nlmsg_type==RTM_NEWLINK && !(update.nlmsg_flags & NLM_F_MULTI));
    assert(!netd_netlink_socket_recv(&io,sizeof(io.data),&received));
    memcpy(&ack,io.data+NLMSG_HDRLEN,sizeof(ack));
    assert(!ack.error && ack.msg.nlmsg_type==RTM_GETLINK);
    request(a,RTM_GETLINK,0);assert(netd_netlink_socket_send(&io,&sent)==0 && sent==17);
    struct nlmsghdr h=receive(a);assert(h.nlmsg_type==RTM_NEWLINK && h.nlmsg_pid==42);
    struct ifinfomsg link;memcpy(&link,io.data+16,sizeof(link));
    assert(link.ifi_index==1 && link.ifi_type==1 && (link.ifi_flags&1));
    attribute(IFLA_IFNAME,"net0",5,16);attribute(IFLA_ADDRESS,actual.mac,6,16);
    attribute(IFLA_MTU,&actual.mtu,4,16);attribute(IFLA_CARRIER,&actual.carrier,1,16);
    assert(find_socket(a)->queue_len==0);
    io.handle=a;io.flags=MSG_PEEK|MSG_TRUNC;
    request(a,RTM_GETLINK,0);assert(netd_netlink_socket_send(&io,&sent)==0);
    io.flags=MSG_PEEK|MSG_TRUNC;
    assert(netd_netlink_socket_recv(&io,sizeof(io.data),&received)==0 && io.flags==NETD_NETLINK_RX_KERNEL);
    receive(a);
    request(a,RTM_GETADDR,0);assert(netd_netlink_socket_send(&io,&sent)==0);
    assert(receive(a).nlmsg_type==RTM_NEWADDR);
    struct ifaddrmsg addr;memcpy(&addr,io.data+16,sizeof(addr));
    assert(addr.ifa_index==1 && addr.ifa_prefixlen==24 && addr.ifa_family==2);
    attribute(IFA_LOCAL,actual.address,4,8);attribute(IFA_ADDRESS,actual.address,4,8);
    attribute(IFA_BROADCAST,actual.broadcast,4,8);attribute(IFA_LABEL,"net0",5,8);
    assert(find_socket(a)->queue_len==0);
    request(a,RTM_GETROUTE,AF_INET);
    assert(!netd_netlink_socket_send(&io,&sent));
    io.flags=0;
    assert(!netd_netlink_socket_recv(&io,sizeof(io.data),&received));
    unsigned route_bytes=(unsigned)received;
    struct nlmsghdr *route=(void *)io.data;
    assert(NLMSG_OK(route,route_bytes) && route->nlmsg_type==RTM_NEWROUTE);
    struct rtmsg *body=NLMSG_DATA(route);
    assert(body->rtm_dst_len==24 && body->rtm_scope==RT_SCOPE_LINK);
    route=NLMSG_NEXT(route,route_bytes);
    assert(NLMSG_OK(route,route_bytes) && route->nlmsg_type==RTM_NEWROUTE);
    body=NLMSG_DATA(route);
    assert(body->rtm_dst_len==0 && body->rtm_table==RT_TABLE_MAIN);
    unsigned attrs=RTM_PAYLOAD(route);
    int found_gateway=0;
    for (struct rtattr *attr=RTM_RTA(body); RTA_OK(attr,attrs); attr=RTA_NEXT(attr,attrs))
        if (attr->rta_type==RTA_GATEWAY && RTA_PAYLOAD(attr)==4 &&
            !memcmp(RTA_DATA(attr),actual.gateway,4)) found_gateway=1;
    assert(found_gateway && !attrs);
    route=NLMSG_NEXT(route,route_bytes);
    assert(NLMSG_OK(route,route_bytes) && route->nlmsg_type==NLMSG_DONE);
    /* BusyBox sends sizeof({nlmsghdr, rtgenmsg}) with unspecified padding. */
    request(a,RTM_GETLINK,0);io.length=20;
    memset(io.data+17,0xa5,3);
    ((struct nlmsghdr *)io.data)->nlmsg_len=20;
    assert(netd_netlink_socket_send(&io,&sent)==0);
    assert(receive(a).nlmsg_type==RTM_NEWLINK);
    request(a,RTM_GETADDR,10);assert(netd_netlink_socket_send(&io,&sent)==0);
    assert(receive(a).nlmsg_type==NLMSG_DONE);
    actual.has_address=0;request(a,RTM_GETADDR,0);
    assert(netd_netlink_socket_send(&io,&sent)==0);assert(receive(a).nlmsg_type==NLMSG_DONE);
    request(a,RTM_GETROUTE,AF_INET); assert(!netd_netlink_socket_send(&io,&sent));
    assert(receive(a).nlmsg_type==NLMSG_DONE);
    attached=0;request(a,RTM_GETLINK,0);assert(netd_netlink_socket_send(&io,&sent)==0);
    assert(receive(a).nlmsg_type==NLMSG_DONE);attached=1;
    request(a,RTM_GETLINK,0);assert(netd_netlink_socket_send(&io,&sent)==0);
    size_t full=find_socket(a)->queue[find_socket(a)->queue_head].length;
    memset(&io,0xa5,sizeof(io));io.handle=a;io.flags=MSG_PEEK|MSG_TRUNC;
    assert(netd_netlink_socket_recv(&io,1,&received)==0 && received==full);
    assert(io.flags==(MSG_TRUNC | NETD_NETLINK_RX_KERNEL) && io.data[1]==0xa5 && find_socket(a)->queue_len==1);
    io.flags=MSG_PEEK;assert(netd_netlink_socket_recv(&io,0,&received)==0 && received==0);
    io.flags=0;assert(netd_netlink_socket_recv(&io,1,&received)==0 && received==1);
    assert(io.flags==(MSG_TRUNC | NETD_NETLINK_RX_KERNEL) && find_socket(a)->queue_len==0);
    request(a,RTM_GETLINK,0);io.length=16;
    assert(netd_netlink_socket_send(&io,&sent)==-22 && find_socket(a)->queue_len==0);
    request(a,RTM_GETLINK,0);io.length=34;memcpy(io.data+20,io.data,14);
    assert(netd_netlink_socket_send(&io,&sent)==-22 && find_socket(a)->queue_len==0);
    request(a,RTM_GETLINK,0);io.length=40;
    ((struct nlmsghdr *)io.data)->nlmsg_len=20;
    memcpy(io.data+20,io.data,20);
    assert(netd_netlink_socket_send(&io,&sent)==-95 && sent==0);
    assert(find_socket(a)->queue_len==0);
    request(a,RTM_NEWLINK,0);assert(netd_netlink_socket_send(&io,&sent)==-95);
    for(unsigned i=0;i<15;i++) {request(a,RTM_GETLINK,0);assert(netd_netlink_socket_send(&io,&sent)==0);}
    assert(find_socket(a)->queue_len==15);
    assert(netd_netlink_socket_poll(a,NETD_POLLOUT,&revents,&error)==0 && revents==NETD_POLLOUT);
    request(a,RTM_GETADDR,0);actual.has_address=1;
    assert(netd_netlink_socket_send(&io,&sent)==0 && find_socket(a)->queue_len==16);
    netd_netlink_socket_state_t saved=*find_socket(a);
    request(a,RTM_GETLINK,0);assert(netd_netlink_socket_send(&io,&sent)==-11 && sent==0);
    assert(!memcmp(&saved,find_socket(a),sizeof(saved)));
    request(a,RTM_GETADDR,0);assert(netd_netlink_socket_send(&io,&sent)==-11 && sent==0);
    assert(!memcmp(&saved,find_socket(a),sizeof(saved)));
    assert(netd_netlink_socket_poll(a,NETD_POLLOUT,&revents,&error)==0 && revents==0);
    for(unsigned i=0;i<15;i++) assert(receive(a).nlmsg_type==RTM_NEWLINK);
    assert(receive(a).nlmsg_type==RTM_NEWADDR && find_socket(a)->queue_len==0);
    /* GETLINK also admits its complete dump into the final free slot. */
    for(unsigned i=0;i<15;i++) {request(a,RTM_GETLINK,0);assert(netd_netlink_socket_send(&io,&sent)==0);}
    request(a,RTM_GETLINK,0);assert(netd_netlink_socket_send(&io,&sent)==0);
    for(unsigned i=0;i<16;i++) assert(receive(a).nlmsg_type==RTM_NEWLINK);
    pacha_fd_t view_fd;
    assert(netd_netlink_socket_readiness(u,&view_fd)==0);
    struct pacha_readiness *view=find_socket(u)->readiness;
    assert(view->identity==u && !(pacha_readiness_load(view)&NETD_POLLIN));
    uint64_t view_before=pacha_readiness_load(view);
    uint64_t read_epoch=pacha_readiness_observe(view).read;
    uint64_t retained = 0;
    assert(netd_netlink_socket_arm(u,91,1,&retained)==0 && retained==1);
    assert(netd_netlink_socket_arm(u,92,1,&retained)==0 && retained==0);
    assert(netd_netlink_socket_arm(u,3,0,&retained)==-9);
    bad_watch_rights=1;assert(netd_netlink_socket_arm(u,93,0,&retained)==-9);bad_watch_rights=0;
    assert(netd_netlink_publish_device(NETD_UEVENT_DRM_CARD0)==0);
    assert(find_socket(u)->queue_len==1 && find_socket(b)->queue_len==0);
    assert((pacha_readiness_load(view)&NETD_POLLIN) && pacha_readiness_load(view)>view_before);
    assert(sends[91] && sends[92]);
    assert(pacha_readiness_observe(view).read>read_epoch);
    read_epoch=pacha_readiness_observe(view).read;
    hungup_fd=91;struct pacha_service_wait_set wait_set={0};
    netd_netlink_socket_reap_hangups(&wait_set);hungup_fd=-1;
    assert(find_socket(u)->watches && find_socket(u)->watches->fd==92 && !find_socket(u)->watches->next);
    assert(netd_netlink_socket_arm(u,93,1,&retained)==0 && retained==1);
    assert(netd_netlink_publish_device(NETD_UEVENT_DRM_CARD0)==0);
    assert(find_socket(u)->queue_len==2);
    read_epoch=pacha_readiness_observe(view).read;
    memset(&io,0,sizeof(io));io.handle=u;
    assert(netd_netlink_socket_recv(&io,sizeof(io.data),&received)==0);
    assert(io.flags == NETD_NETLINK_RX_KERNEL);
    assert(received >= 2 && io.data[received-1] == 0 && io.data[received-2] != 0);
    assert(!strcmp((char *)io.data,"change@/devices/pci0000:00/0000:00:03.0/virtio1/drm/card0"));
    assert((pacha_readiness_load(view)&NETD_POLLIN) && pacha_readiness_observe(view).read==read_epoch);
    assert(netd_netlink_socket_recv(&io,sizeof(io.data),&received)==0);
    assert(!(pacha_readiness_load(view)&NETD_POLLIN));
    assert(pacha_readiness_observe(view).read==read_epoch);
    assert(netd_netlink_publish_device(netd_drm_hotplug_event(0, 0, 2 << 3)) == 0);
    assert(netd_netlink_socket_recv(&io,sizeof(io.data),&received)==0);
    assert(!strcmp((char *)io.data,"change@/devices/pci0000:00/0000:00:02.0/drm/card0"));
    int hotplug = 0, drm_major = 0, drm_minor = 0;
    for (size_t n = 0; n < received; n += strlen((char *)io.data+n)+1) {
        hotplug |= !strcmp((char *)io.data+n, "HOTPLUG=1");
        drm_major |= !strcmp((char *)io.data+n, "MAJOR=226");
        drm_minor |= !strcmp((char *)io.data+n, "MINOR=0");
    }
    assert(hotplug && drm_major && drm_minor);
    netd_input_uevent_descriptor_t mouse = {.event_index = 1,
        .capabilities = NETD_INPUT_CAP_RELATIVE, .action = NETD_UEVENT_ADD};
    assert(netd_netlink_publish_device(netd_input_uevent_encode(mouse)) == 0);
    assert(netd_netlink_socket_recv(&io, sizeof(io.data), &received) == 0);
    int major = 0, minor = 0;
    for (size_t pos = 0; pos < received;) {
        const char *field = (const char *)io.data + pos;
        major |= strcmp(field, "MAJOR=13") == 0;
        minor |= strcmp(field, "MINOR=65") == 0;
        pos += strlen(field) + 1;
    }
    assert(major && minor);
    power_record = "POWER_SUPPLY_NAME=../unexpected";
    assert(netd_netlink_publish_supply(111) == -22);
    assert(!find_socket(u)->queue_len);
    power_record = "POWER_SUPPLY_NAME=ADP1";
    assert(netd_netlink_publish_supply(111) == 0);
    assert(netd_netlink_socket_recv(&io, sizeof(io.data), &received) == 0);
    assert(!strcmp((char *)io.data, "change@/devices/virtual/power_supply/ADP1"));
    assert(io.flags == NETD_NETLINK_RX_KERNEL);
    assert(netd_netlink_socket_dup(u)==0);
    assert(netd_netlink_socket_close(u)==0 && find_socket(u)->readiness==view);
    assert(netd_netlink_socket_close(a)==0);assert(netd_netlink_socket_close(b)==0);
    uint64_t auto_handle;assert(netd_netlink_socket_open(NETD_SOCK_RAW,0,19,&auto_handle)==0);
    request(auto_handle,RTM_GETLINK,0);assert(netd_netlink_socket_send(&io,&sent)==0);
    assert(find_socket(auto_handle)->bound && receive(auto_handle).nlmsg_pid!=0);
    netd_netlink_bind_t membership = {.handle=auto_handle, .operation=NETD_NETLINK_JOIN_GROUP,
        .group_number=RTNLGRP_IPV4_IFADDR};
    assert(!netd_netlink_socket_bind(&membership));
    membership.group_number=RTNLGRP_IPV4_ROUTE;
    assert(!netd_netlink_socket_bind(&membership));
    for (int connected=1; connected>=0; --connected) {
        actual.has_address=connected;
        netd_netlink_ipv4_changed();
        netd_netlink_ipv4_changed();
        assert(find_socket(auto_handle)->queue_len==2);
        for (int routes=0; routes<=1; ++routes) {
            io=(netd_io_t){.handle=auto_handle};
            assert(!netd_netlink_socket_recv(&io,sizeof(io.data),&received));
            assert(io.addr.addr_be==(routes ? RTMGRP_IPV4_ROUTE : RTMGRP_IPV4_IFADDR));
            unsigned bytes=received, records=0;
            for (struct nlmsghdr *msg=(void *)io.data; NLMSG_OK(msg,bytes); msg=NLMSG_NEXT(msg,bytes)) {
                assert(!msg->nlmsg_flags && !msg->nlmsg_seq && !msg->nlmsg_pid);
                int type=routes ? (connected ? RTM_NEWROUTE : RTM_DELROUTE)
                                : (connected ? RTM_NEWADDR : RTM_DELADDR);
                assert(msg->nlmsg_type==type);
                ++records;
            }
            assert(!bytes && records==(routes ? 2u : 1u));
        }
    }
    assert(netd_netlink_socket_close(auto_handle)==0);assert(netd_netlink_socket_close(u)==0);
    puts("netlink route: PASS");
}
