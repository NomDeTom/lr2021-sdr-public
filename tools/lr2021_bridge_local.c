/* SPDX-License-Identifier: MIT */
/* Bridge protocol server for a local spidev/libgpiod LR2021, for the Luckfox
 * Lyra Zero W (or another Linux SPI host). TCP for the USB NCM gadget, or a
 * tty for the ACM gadget; --sim replaces the radio for off-hardware tests. */
#define _DEFAULT_SOURCE
#include "host_internal.h"
#include "lr2021_sim.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile sig_atomic_t stopping;
static lrh_fd g_listener=LRH_NO_FD, g_client=LRH_NO_FD;
static void on_signal(int s) { (void)s; stopping=1;
    if(g_client!=LRH_NO_FD)lrh_shutdown(g_client);
    if(g_listener!=LRH_NO_FD)lrh_shutdown(g_listener); }

static int configure(void *c, const lr2021_iq_rx *rx, uint16_t *errors)
{ lr2021_iq_dev *d=c; int e=lr2021_iq_dev_configure(d,rx); *errors=d->errors; return e; }
static uint64_t clock_us(void *c) { (void)c; return lrh_now_us(); }
static void sleep_cb(void *c, unsigned us) { (void)c; lrh_sleep_us(us); }

/* key=value,key=value; a part without '=' continues the previous value, so
 * rfsw=8:2,10:0 stays whole. */
static int parse_device(lr2021_host_args *a, const char *s, char *err, size_t n)
{
    char buf[1024], key[64]="", value[512]="";
    if(strlen(s)>=sizeof(buf)){ snprintf(err,n,"device argument too long"); return -1; }
    strcpy(buf,s);
    for(char *part=strtok(buf,",");;part=strtok(NULL,",")) {
        char *eq=part?strchr(part,'='):NULL;
        if(part && !eq) {
            if(!key[0] || strlen(value)+strlen(part)+2>sizeof(value)){ snprintf(err,n,"bad device argument near '%s'",part); return -1; }
            strcat(value,","); strcat(value,part); continue;
        }
        if(key[0]) {
            int r=lr2021_host_args_set(a,key,value);
            if(r){ snprintf(err,n,r>0?"unknown device key '%s'":"bad value for '%s'",key); return -1; }
        }
        if(!part)break;
        *eq=0;
        if(strlen(part)>=sizeof(key) || strlen(eq+1)>=sizeof(value)){ snprintf(err,n,"device argument too long"); return -1; }
        strcpy(key,part); strcpy(value,eq+1);
    }
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s [-d key=value,...] [-a ADDR] [-p PORT] [--serial TTY]\n"
        "          [--max-read N] [--check-bytes N] [--predict N] [--once]\n"
        "  -d lyra=1,...     local backend, see docs/host-sdr.md; default lyra=1\n"
        "  -d sim=tone       simulator, for a dry run without a radio\n"
        "  -a 0.0.0.0        listen address (TCP); default 127.0.0.1\n"
        "  -p 51021          listen port (TCP); 0 picks a free port\n"
        "  --serial TTY      serve a tty (USB ACM gadget) instead of TCP\n"
        "  --max-read N      SPI FIFO read size, default 1020\n"
        "  --check-bytes N   flag-check interval, default 4096\n"
        "  --predict N       read FIFO level every Nth pass, default 0 (every pass)\n"
        "  --gain-every N    read the AGC step every Nth pass, 0 = off, default 64\n"
        "  --once            serve one TCP client, then exit\n", prog);
}

int main(int argc, char **argv)
{
    const char *device="lyra=1", *address="127.0.0.1", *serial_path=NULL;
    unsigned port=51021, max_read=1020, check_bytes=4096, predict=0, gain_every=64;
    int once=0, gap_tolerant=0;
    for(int i=1;i<argc;i++) {
        const char *o=argv[i], *v=i+1<argc?argv[i+1]:NULL;
        if(!strcmp(o,"-h") || !strcmp(o,"--help")){ usage(argv[0]); return 0; }
        if(!strcmp(o,"--once")){ once=1; continue; }
        if(!strcmp(o,"--gap-tolerant")){ gap_tolerant=1; continue; }
        if(!v){ fprintf(stderr,"%s needs a value\n",o); return 2; }
        if(!strcmp(o,"-d") || !strcmp(o,"--device")){ device=v; i++; }
        else if(!strcmp(o,"-a") || !strcmp(o,"--address")){ address=v; i++; }
        else if(!strcmp(o,"-p") || !strcmp(o,"--port")){ port=(unsigned)strtoul(v,NULL,0); i++; }
        else if(!strcmp(o,"--serial")){ serial_path=v; i++; }
        else if(!strcmp(o,"--max-read")){ max_read=(unsigned)strtoul(v,NULL,0); i++; }
        else if(!strcmp(o,"--check-bytes")){ check_bytes=(unsigned)strtoul(v,NULL,0); i++; }
        else if(!strcmp(o,"--predict")){ predict=(unsigned)strtoul(v,NULL,0); i++; }
        else if(!strcmp(o,"--gain-every")){ gain_every=(unsigned)strtoul(v,NULL,0); i++; }
        else { fprintf(stderr,"unknown option '%s'\n",o); usage(argv[0]); return 2; }
    }
#ifdef SIGPIPE
    signal(SIGPIPE,SIG_IGN);
#endif
    signal(SIGINT,on_signal); signal(SIGTERM,on_signal);

    char err[256];
    lr2021_host_args a; lr2021_host_args_init(&a);
    if(parse_device(&a,device,err,sizeof(err))){ fprintf(stderr,"lr2021_bridge_local: %s\n",err); return 2; }
    bool sim=a.sim_pattern>=0;
    lr2021_iq_bus bus; lr2021_iq_board board={0};
    lr2021_sim simdev; lr2021_iq_dev dev; void *spi_ctx=NULL;
    if(sim) {
        lr2021_sim_init(&simdev);
        simdev.clock=clock_us; simdev.sleep=sleep_cb;
        simdev.pattern=a.sim_pattern; simdev.tone_hz=a.sim_tone_hz?a.sim_tone_hz:154810000u;
        simdev.stall_tolerant=true;
        bus=lr2021_sim_bus(&simdev);
    } else {
        if(lrh_parse_board(&a,&board)){ fprintf(stderr,"lr2021_bridge_local: bad tcxo or rfsw\n"); return 2; }
        if(!(spi_ctx=lrh_spidev_open(&bus,&a,err,sizeof(err)))){ fprintf(stderr,"lr2021_bridge_local: %s\n",err); return 1; }
    }
    const lr2021_iq_rx rx={154785000,31250,13,0,LR2021_IQ_PATH_AUTO,0,0,0};
    int e=lr2021_iq_dev_open(&dev,&bus,&board,&rx);
    if(e){ fprintf(stderr,"lr2021_bridge_local: radio setup failed: %s\n",lr2021_iq_strerror(e)); return 1; }
    lr2021_bridge_radio radio={&dev,&dev.hal,&dev.board,configure,rx,
        (uint8_t)dev.profile.fw_major,(uint8_t)dev.profile.fw_minor,
        LR2021_BRIDGE_CAP_RX|LR2021_BRIDGE_CAP_TX|LR2021_BRIDGE_CAP_TIMED_TX|
        LR2021_BRIDGE_CAP_LIVE_GAIN|LR2021_BRIDGE_CAP_RATE_250K,
        sim?"lr2021-sdr local simulator":"lr2021-sdr local spidev",
        sim?"sim-local":"lyra-spidev"};

    if(serial_path) {
        g_client=lrh_serial_open(serial_path,115200,err,sizeof(err));
        if(g_client==LRH_NO_FD){ fprintf(stderr,"lr2021_bridge_local: %s\n",err); return 1; }
        lrh_server *s=lrh_server_start_serial(g_client,&radio,LR2021_BRIDGE_TX_CAPACITY,true);
        if(!s){ fprintf(stderr,"lr2021_bridge_local: cannot start server\n"); lrh_close(g_client); return 1; }
        lrh_server_tune(s,max_read,check_bytes);
        lrh_server_predict(s,predict);
        lrh_server_gain_every(s,gain_every);
        if(gap_tolerant)lrh_server_gap_tolerant(s,true);
        lrh_server_wait(s); lrh_server_free(s);
        lrh_close(g_client); g_client=LRH_NO_FD;
        if(spi_ctx)lrh_spidev_close(spi_ctx);
        return 0;
    }

    g_listener=lrh_tcp_listen(address,port,err,sizeof(err));
    if(g_listener==LRH_NO_FD){ fprintf(stderr,"lr2021_bridge_local: %s\n",err); return 1; }
    printf("lr2021_bridge_local: port %u\n",lrh_tcp_port(g_listener)); fflush(stdout);
    do {
        g_client=lrh_tcp_accept(g_listener,200,NULL,0);
        if(g_client==LRH_NO_FD)continue;
        lrh_server *s=lrh_server_start(g_client,&radio,LR2021_BRIDGE_TX_CAPACITY);
        if(s) {
            lrh_server_tune(s,max_read,check_bytes);
            lrh_server_predict(s,predict);
            lrh_server_gain_every(s,gain_every);
            if(gap_tolerant)lrh_server_gap_tolerant(s,true);
            lrh_server_wait(s); lrh_server_free(s);
        }
        lrh_close(g_client); g_client=LRH_NO_FD;
    } while(!once && !stopping);
    lrh_close(g_listener); g_listener=LRH_NO_FD;
    if(spi_ctx)lrh_spidev_close(spi_ctx);
    return 0;
}
