"""RX2/RX3/RX4 主机回归。在 MCU 正本运行，用 GCC 编译实际计数、服务和 END 逻辑，外设由测试桩模拟。"""
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]


def section(file, start, stop):
    text = (ROOT / file).read_text(encoding="utf-8")
    i = text.index(start)
    return text[i:text.index(stop, i)]


def run():
    vendor = "VENDOR/vendor_stm32_encoder_adc.c"
    code = r"""
#include <assert.h>
#include <stdio.h>
#include "adc_stream_service.c"
#include "vendor_stm32_encoder_adc.h"
#define DMA_LISR_TCIF0 1
#define TIM_CR1_CEN 1
#define TIM_CCER_CC1E 1
#define VENDOR_ADC_DMA_BUFFER_SIZE 1024U
#define VENDOR_ADC_DMA_HALF_SIZE 512U
static struct {unsigned LISR,NDTR,CR1,CR,CNT,CCER;} mock;
#define DMA2 (&mock)
#define DMA2_Stream0 (&mock)
#define TIM2 (&mock)
#define TIM3 (&mock)
static unsigned vendor_adc_counts_per_rev;
""" + section(vendor, "static uint16_t vendor_adc_dma_buffer[",
              "/**\n * @brief 归一化") + section(vendor, "static uint32_t vendor_adc_completed_sample_total(void)",
                                             "/**\n * @brief 配置 GPIOA0") + r"""
#define DMA_LISR_HTIF0 2U
#define DMA_IT_HTIF0 DMA_LISR_HTIF0
#define DMA_IT_TCIF0 DMA_LISR_TCIF0
#define DMA_IT_TEIF0 4U
#define DMA_IT_DMEIF0 8U
#define DMA_IT_FEIF0 16U
#define DMA_SxCR_EN 1U
#define RESET 0
#define TIM_Cmd(t,x) ((void)0)
#define TIM_CCxCmd(t,c,x) ((void)0)
#define vendor_adc_delay_us(x) ((void)0)
#define ADC_Cmd(a,x) ((void)0)
#define NVIC_DisableIRQ(i) ((void)0)
#define NVIC_ClearPendingIRQ(i) ((void)0)
#define DMA_Cmd(d,x) (mock.CR=0,mock.LISR|=DMA_LISR_TCIF0)
#define DMA_GetCurrDataCounter(d) mock.NDTR
#define DMA_ClearITPendingBit(d,flag) (mock.LISR&=~(flag))
#define DMA_GetITStatus(d,flag) (mock.LISR&(flag))
#define vendor_adc_wait_dma_disabled() ((void)0)
#define vendor_adc_clear_dma_pending() (mock.LISR=0)
static unsigned expected;
static void collect(const uint8_t *p,uint32_t n,void *ctx){
    while(n--) {assert(*p++==(uint8_t)expected); expected++;}
}
static vendor_stm32_encoder_adc_sample_handler_t vendor_adc_sample_handler=collect;
static void *vendor_adc_sample_context;
""" + section(
    vendor, "static void vendor_adc_emit_dma_samples(", "/**\n * [NEW] 用 TIM5") + section(
    vendor, "void vendor_stm32_encoder_adc_stop(void)", "/**\n * @brief 暂停新的") + section(
    vendor, "void vendor_stm32_encoder_adc_dma_irq_handler(void)", "/**\n * @brief 保留的 TIM2") + r"""
static void check_tail(void){
    for(unsigned i=0;i<1024;i++) vendor_adc_dma_buffer[i]=i;
    for(unsigned base=0;base<=512;base+=512){
        for(unsigned n=0;n<=1024;n++){
            vendor_adc_reset_debug_counters();
            vendor_adc_acquisition_active=1;
            expected=vendor_adc_dma_emit_position=base;
            mock.CNT=n;
            mock.CR=1;mock.NDTR=1024-(base+n)%1024;
            mock.LISR=n==1024?3:n<512?0:base?DMA_LISR_TCIF0:DMA_LISR_HTIF0;
            vendor_stm32_encoder_adc_stop();
            assert(expected==base+n);
            assert(vendor_adc_rev_log.dma_late==(n==1024));
            assert(vendor_adc_rev_log.trigger_total==n && !vendor_adc_rev_log.trigger_mismatch);
        }
    }
    vendor_adc_acquisition_active=1;
    vendor_adc_reset_debug_counters();
    mock.CR=1;mock.LISR=DMA_LISR_TCIF0;
    expected=0;vendor_adc_emit_dma_samples(0,512);
    assert(vendor_adc_rev_log.dma_late==1);
    for(unsigned flags=1;flags<=3;flags++){
        vendor_adc_reset_debug_counters();
        expected=vendor_adc_dma_emit_position=flags==1?512:0;
        mock.CR=1;mock.LISR=flags;
        vendor_stm32_encoder_adc_dma_irq_handler();
        assert(expected==(flags==2?512:1024));
        assert(vendor_adc_rev_log.dma_late==(flags==3));
    }
}
static int busy, idle, lines;
static unsigned usb;
static char last[1024];
static platform_status_t write_line(platform_debug_uart_t *uart, const uint8_t *data, uint32_t n){
    if (busy) return PLATFORM_BUSY;
    assert(n < sizeof last);
    memcpy(last,data,n); last[n]=0; lines++;
    return PLATFORM_OK;
}
static const platform_debug_uart_ops_t ops={.write_bytes=write_line};
static platform_debug_uart_t uart={.ops=&ops};
static const platform_board_t board={.debug_uart=&uart};
const platform_board_t *platform_board_get(void){return &board;}
platform_status_t platform_board_set_enable(uint8_t high){assert(0);return PLATFORM_ERROR;}
static uint32_t vendor_usb_cdc_tx_completed(void){return usb;}
static uint8_t vendor_usb_cdc_tx_idle(void){return idle;}
void vendor_stm32_encoder_adc_get_debug(vendor_stm32_encoder_adc_debug_t *a){
    memset(a,0,sizeof(*a));
    a->samples_emitted=vendor_adc_debug_samples_emitted;
    a->valid_z_count=vendor_adc_valid_z_count;
    a->first_z_sample=vendor_adc_first_z_sample;
    a->last_z_sample=vendor_adc_z_last_total;
    a->bad_rev_count=vendor_adc_debug_bad_rev_count;
    a->gap_samples=vendor_adc_debug_gap_samples;
    a->extra_samples=vendor_adc_debug_extra_samples;
}
""" + section("APP/app_main.c","static char capture_line[", "#define APP_DEBUG_REPORT_PERIOD_US") + r"""
static platform_status_t tx(const uint8_t *p,uint32_t n){
    if(busy) return PLATFORM_BUSY;
    for(unsigned k=0;k<n;k++) assert(p[k]==0x37);
    usb+=n; return PLATFORM_OK;
}
static platform_status_t start(platform_adc_stream_t *s){
    vendor_adc_reset_debug_counters();return PLATFORM_OK;
}
static platform_status_t stop(platform_adc_stream_t *s){return PLATFORM_OK;}
static platform_status_t ppr(platform_adc_stream_t *s,uint16_t w){
    vendor_adc_counts_per_rev=w;return PLATFORM_OK;
}
static const platform_adc_stream_ops_t adc_ops={.start=start,.stop=stop,.set_points_per_rev=ppr};
static platform_adc_stream_t adc={.ops=&adc_ops};

int main(void){
    check_tail();
    mock.CR1=1;
    vendor_adc_counts_per_rev=4000;
    vendor_adc_reset_debug_counters();
    vendor_adc_update_rev_count(0,0); /* CC1 关门时 Z 只用于测速 */
    assert(!vendor_adc_valid_z_count);
    mock.CCER=1;
    vendor_adc_update_rev_count(4000,3998); /* 两笔未完成 */
    vendor_adc_update_rev_count(8000,8001); /* 样本超前 */
    assert(vendor_adc_rev_log.trigger_mismatch==2 && !vendor_adc_debug_bad_rev_count);
    vendor_adc_reset_debug_counters();
    vendor_adc_update_rev_count(65535,65534);
    mock.CNT=3999;
    assert(vendor_adc_trigger_total()==69535);
    vendor_adc_update_rev_count(vendor_adc_trigger_total(),69535);
    assert(!vendor_adc_debug_bad_rev_count && vendor_adc_rev_log.dma_bad_rev==1);
    /* 最后一个触发丢了，即使每个 Z 都正常，停止时也必须发现。 */
    mock.CNT=4000; mock.NDTR=1024-69535%1024; mock.LISR=0;
    vendor_adc_debug_samples_emitted=69535;
    vendor_adc_dma_emit_position=69535%1024;
    vendor_stm32_encoder_adc_stop();
    assert(vendor_adc_rev_log.trigger_mismatch==1 && vendor_adc_rev_log.trigger_total==69536);
    vendor_adc_acquisition_active=1;
    for(unsigned i=0;i<=8192;i++){
        unsigned h=i/512;
        mock.NDTR=1024-i%1024;
        /* Z 可以落在 DMA 处理前、软件计数更新后但清标志前、清标志后。 */
        for(unsigned lag=0;lag<=1 && lag<=h;lag++){
            vendor_adc_debug_dma_half_irq_count=(h-lag+1)/2;
            vendor_adc_debug_dma_full_irq_count=(h-lag)/2;
            mock.LISR=0;
            if(!lag) assert(vendor_adc_completed_sample_total()==i);
            mock.LISR=(h && !(h%2));
            assert(vendor_adc_completed_sample_total()==i);
            if(i && i%1024==0){
                mock.NDTR=0;
                assert(vendor_adc_completed_sample_total()==i);
                mock.NDTR=1024;
            }
        }
    }
    /* 两档覆盖全部 512 个启动相位，交替在中断登记前后采样。 */
    for(unsigned w=2000;w<=4000;w+=2000){
        vendor_adc_counts_per_rev=w;
        for(unsigned first=0;first<512;first++){
            vendor_adc_reset_debug_counters();
            for(unsigned j=0;j<=1500;j++){
                unsigned n=first+j*w;
                /* 每隔一圈有一笔已触发、尚未写入 DMA。 */
                unsigned completed=n-j%2,h=completed/512,done=h-((j/2)%2);
                vendor_adc_debug_dma_half_irq_count=(done+1)/2;
                vendor_adc_debug_dma_full_irq_count=done/2;
                mock.NDTR=1024-completed%1024;
                mock.CNT=n%65536;
                vendor_adc_update_rev_count(vendor_adc_trigger_total(),vendor_adc_completed_sample_total());
            }
            assert(vendor_adc_debug_bad_rev_count==0 && vendor_adc_rev_log.peak==0);
            assert(!vendor_adc_rev_log.trigger_mismatch && vendor_adc_rev_log.in_flight==750);
            assert(vendor_adc_rev_log.dma_bad_rev==1500);
            assert(vendor_adc_z_last_total==first+1500*w);
        }
    }
    adc_stream_service.adc_stream=&adc;
    adc_stream_service.state=ADC_STREAM_SERVICE_STOPPED;
    adc_stream_service_set_tx_handler(tx);
    adc_stream_service_set_report_handler(app_capture_report);
    unsigned char chunk[512]; memset(chunk,0x37,sizeof chunk);
    for(int j=0;j<10;j++){
        unsigned w=j%2?2000:4000, n=w*20+23;
        char sid[32],query[32],saved[1024];
        sprintf(sid,"SID %d",100+j);sprintf(query,"END? %d",100+j);
        adc_stream_service_handle_uart_line(sid);
        adc_stream_service_handle_uart_line(w==4000?"PPR 4000":"PPR 2000");
        assert(adc_stream_service_start()==PLATFORM_OK);
        assert(vendor_adc_counts_per_rev==w);
        assert(strstr(last,"rx=2 fw=4"));
        if(j<8) printf("%s",last);
        vendor_adc_rev_log.z_preemptions=7;
        int before=lines;
        adc_stream_service_handle_uart_line(query);
        assert(lines==before);
        for(unsigned i=0;i<=20;i++){
            int shift=0;
            if(j/2==1 && i<6) shift=i%2;
            if(j/2==2 && i<6) shift=i<=3?i:6-i;
            if(j/2==3) shift=i%2;
            unsigned total=3+i*w+shift;
            mock.CNT=total%65536;
            vendor_adc_update_rev_count(vendor_adc_trigger_total(),total-(j<2?i%2:0));
        }
        assert(vendor_adc_rev_log.peak==(j/2==2?3:(j<2 || j>=8)?0:1));
        assert(vendor_adc_rev_log.count==(j/2==3?16:(j<2 || j>=8)?0:6));
        for(unsigned i=0;i<n;i+=512){
            unsigned len=n-i>512?512:n-i;
            adc_stream_service_adc_queue_push_block(chunk,len);
            vendor_adc_debug_samples_emitted+=len;
            busy=1;assert(adc_stream_service_send_adc_chunk()==PLATFORM_BUSY);
            busy=0;assert(adc_stream_service_send_adc_chunk()==PLATFORM_OK);
        }
        vendor_adc_rev_log.trigger_total=n;
        if(j==8) vendor_adc_rev_log.dma_late=1;
        if(j==9) vendor_adc_rev_log.trigger_mismatch=1;
        assert(adc_stream_service_stop()==PLATFORM_OK);
        idle=0;adc_stream_service_finish_stop_if_drained();assert(lines==before);
        idle=1;busy=1;adc_stream_service_finish_stop_if_drained();assert(lines==before);
        busy=0;app_capture_flush();adc_stream_service_finish_stop_if_drained();
        assert(lines==before+1 && !adc_stream_service.stop_requested);
        if(j==8){
            assert(strstr(last," ov=1 ") && strstr(last," late=1 ") && strstr(last," zb=0 "));
            continue;
        }
        if(j==9){
            assert(strstr(last," ov=1 ") && strstr(last," terr=1 ") && strstr(last," zb=0 "));
            break;
        }
        assert(strstr(last,"rx=2 fw=4 zpre=7 late=0"));
        if(j<2) assert(strstr(last," terr=0 ip=10 dz=20 "));
        strcpy(saved,last);printf("%s",last);
        adc_stream_service_handle_uart_line("END? 99");
        adc_stream_service_handle_uart_line("END? 0");
        adc_stream_service_handle_uart_line("END? 1000000000");
        assert(lines==before+1);
        usb+=77;busy=1;adc_stream_service_handle_uart_line(query);
        busy=0;app_capture_flush();
        assert(lines==before+2 && strcmp(last,saved)==0);
    }
    return 0;
}
"""
    with TemporaryDirectory() as folder:
        exe = Path(folder) / "rx2.exe"
        subprocess.run(["gcc", "-std=c11", "-O2", "-ISERVICE", "-IVENDOR", "-IPLATFORM",
                        "-x", "c", "-", "-o", str(exe)], input=code.encode(), cwd=ROOT, check=True)
        output = subprocess.check_output([str(exe)], cwd=ROOT, timeout=15)
        return [line for line in output.decode().splitlines() if line]


if __name__ == "__main__":
    print("\n".join(run()))
