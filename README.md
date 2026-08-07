# 8_7_project2

rtl로 짠 7x13커널을 이용하는 cfar ca 가속기

axi 통신을 이용함.
공통의 on off 스위치 이용함
rap arround 방식이며 이를 위한 6행, 12열 재전송 로직 있음 6행 전송은 첫 ip가 담당하며 앞의 데이터를 256 x 6 데이터 clk동안 멈추고, 12열 재전송(해석)은 determin이 다루며 12clk동안 핑퐁버퍼를 제외한 전체 라인을 멈춘다
라인 버퍼 기반의 커널 필터 가속기이기에 약간의 개조를 해서 cfar 말고 같은 사이즈의 커널 필터용도로도 써먹을수있음
fft ip - cfar - dam ip 순으로 적용하였다.
주의 eclypse z7은 vitis의 tcp 예제를 바로 쓸수없음 다음의 사항을 반영할것

vivado에서 비트스트림을 생성한걸 기반으로 플렛폼을 만든 경우 다음을 진행해야함 C:/Users/kimmi/vitis_work/(Recent Workspaces)/(플렛폼 이름)/ps7_cortexa9_0/standalone_ps7_cortexa9_0/bsp/libsrc/lwip220/src/lwip-2.2.0/contrib/ports/xilinx/netif/xemacpsif_physpeed.c

를 로컬디스크c or 위치에따라 다른 곳에서 검색후 맨 아래에 
// Vitis 2025.x lwip220 Linker Error Fix (Dummy Function) 
void MacConfig_SgmiiPcs(XEmacPs *xemacpsp, u32_t phy_addr) { (void)xemacpsp; (void)phy_addr; } 를 추가해줄것

vitis는 tcp_client 예제 이용하고 main문과 tcp_pref 말고는 수정사항이 없었다 zynq에서 타이머 키는것 진행해야하고 예제에서 필요로하는 설정 조건 맞추는것은 따로 진행해야한다.



---- 수정사항 ---- 

4번 감지 ip를 2 stage 구조로 변경하였음 - 100Mhz 까지 동작 가능한 ip로 변경하였음
append는 따로 이용 안하는데 sum에서 지워도 됨 

vitis_cfar_solo_test는 cfar 단독으로 Pfa 어떻게 나오는지 확인하기 위함
dma0를 cfar에 직결해주고 저걸 쓰면 됨 + matlab 측정코드는 동일한것 이용할것
