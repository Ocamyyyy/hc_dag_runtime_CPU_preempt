/* The ImageMake executable alone enables the validated RPTest GPIO/mailbox API.
 * Include the unchanged DAGTest Linux transport so its static helpers are shared.
 */
#include "../hw/linux_w3.c"

int im_linux_enable(Hardware *h) {
    if(!h || !h->hardware || h->p.bus.write || h->p.active || h->active)
        return errorf("ImageMake Linux access requires exclusive idle hardware");
    const uint32_t addresses[]={GPIO_BASE,GUARD_BASE};
    for(unsigned i=0;i<2;i++) {
        char driver[128],chip[PATH_MAX];
        if(!platform_driver(addresses[i],driver,sizeof driver))continue;
        if(strcmp(driver,"gpio-xilinx") || chip_for(addresses[i],i?2:64,chip,sizeof chip))return -1;
        int fd=open(chip,O_RDONLY|O_CLOEXEC);
        if(fd<0)return errorf("ImageMake GPIO open failed");
        if(!i) {
            h->gpio_in=request_lines(fd,32,32,0,0);
            if(h->gpio_in<0){close(fd);return -1;}
            h->gpio_out=request_lines(fd,0,32,1,h->p.shadow);
            if(h->gpio_out<0){close(fd);return -1;}
        } else {
            h->guard_out=request_lines(fd,0,2,1,mmread(h,2,0));
            if(h->guard_out<0){close(fd);return -1;}
        }
        close(fd);
    }
    h->p.bus.write=buswrite;
    return 0;
}
