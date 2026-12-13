# Real-Time FMCW Radar Signal Processing on Eclypse Z7

A single AXI DMA connects the Zynq-7000 processor to a streaming FPGA pipeline. The FPGA runs two windowed FFTs and 2-D CA-CFAR. The processor selects up to 20 range–Doppler bin pairs per frame for UART output.

Infineon 24 GHz 레이더의 **2채널 데이터를 16 FPS로 처리**하는 시스템입니다. FPGA에서 거리·도플러 변환과 검출을 수행하고, Arm 프로세서가 검출 결과에서 인접한 중복 후보를 걸러 PC에 좌표를 전송합니다.

[실시간 시스템](#live) · [좌표 선별과 UART](#uart) · [CA-CFAR 구조](#rtl) · [검증 결과](#results) · [공개 코드](#setup)

<a id="live"></a>

## 실시간 시스템

PS는 TCP로 레이더에 모드 4 설정(`03WI 4`)을 요청하고, 준비가 확인되면 UDP 수신 큐에서 데이터를 읽습니다. **AXI DMA 한 개(DMA0)**의 MM2S 채널이 입력을 PL로 보내고, S2MM 채널이 CFAR 결과를 DDR에 기록합니다.

```mermaid
flowchart TD
    CTRL["PS · 레이더 모드 4 설정"] -->|TCP · 03WI 4| RAD["Infineon 24 GHz · 2채널"]
    RAD -->|UDP| RX["PS · DDR 수신 큐"]
    subgraph PL["PL · 신호 처리"]
        WR["거리 방향 윈도잉"] --> R["Range FFT"]
        R --> T["전치 버퍼"]
        T --> WD["도플러 방향 윈도잉"]
        WD --> D["Doppler FFT"]
        D --> C["2-D CA-CFAR"]
    end
    RX -->|DMA0 · MM2S| WR
    C -->|DMA0 · S2MM| MEM["DDR · 두 안테나의 CFAR 결과"]
    MEM --> SEL["PS · ANT0 후보 선별 및 좌표 보정"]
    SEL -->|UART · 최대 20개 좌표 쌍| PC["PC · 시각화"]
```

| 구간 | 프레임 처리 방식 |
| --- | --- |
| 입력 · MM2S | 128개 Chirp 각각에서 ANT0, ANT1 순으로 복소 샘플 128개씩 전송합니다. 한 번에 512바이트, 프레임당 256회입니다. |
| PL 내부 | 거리 방향 윈도잉과 Range FFT를 거친 값을 전치 버퍼에서 거리 빈별로 재배열합니다. 도플러 방향 윈도잉과 Doppler FFT를 거쳐 CA-CFAR로 전달합니다. |
| 출력 · S2MM | 안테나별 128행, 총 256행을 DDR로 받습니다. 행마다 32비트 값 128개가 있어 프레임당 128 KiB입니다. |
| PS 후처리 | DMA가 기록을 끝낸 행부터 검사합니다. 256행의 수신과 검사를 모두 마치면 선별한 좌표를 출력합니다. |

실내 시연에서 두 채널의 128 × 128 프레임을 16 FPS로 수신해 관측 구간 동안 프레임 유실 없이 처리했습니다. 복도 실험에서는 약 13~15 m 떨어진 사람을 검출했습니다. 이 거리는 해당 실험에서 관측한 값입니다.

<a id="uart"></a>

## PS 좌표 선별과 UART 출력

PL에서 DDR로는 두 안테나의 전체 검출 맵을 전송합니다. PS의 `service_cfar_result()`가 **ANT0에서 좌표를 선별**하고, `xil_printf()`가 그 결과를 UART로 출력합니다.

1. **후보 추출** — 현재 프레임에서 ANT0의 CFAR 출력 전력이 50,000을 초과하는 셀을 후보로 사용합니다.
2. **인접 중복 억제** — 이미 선택한 점과 비교해 거리 빈과 도플러 빈의 차이가 모두 3 이하면 새 후보를 건너뜁니다. 먼저 선택한 점을 유지하므로 인접 영역의 최댓값을 보장하지 않습니다.
3. **개수 제한** — 프레임당 최대 20개를 보관합니다. 목록이 가득 차면 인접 중복 검사를 통과한 새 후보가 현재 최약 후보보다 강할 때만 교체합니다.
4. **좌표 출력** — 첫 프레임은 건너뜁니다. 이후 후보가 있는 프레임에서 보정한 `(거리 빈, 상대 도플러 빈)` 쌍을 이어 쓰고 줄을 바꿉니다. 후보가 없으면 좌표 줄을 출력하지 않습니다.

예를 들어 원시 빈 쌍이 `(10,125)`이면 UART에는 `(13,0)`이 표시됩니다. 거리 빈은 3을 더해 128로 나눈 나머지로, 도플러 빈은 125를 기준으로 128 주기를 반영한 상대값으로 변환합니다. 좌표 메시지에는 전력값이나 물리 단위(m, m/s)가 포함되지 않습니다.

<a id="rtl"></a>

## CA-CFAR 구조

[최상위 RTL](./cfar_full_chain_global_ce_top/cfar_full_chain_global_ce_top)은 FFT 결과를 AXI4-Stream으로 받아 각 셀의 전력을 계산합니다. 주변 잡음보다 충분히 강한 셀은 전력값을 출력하고 나머지 셀은 0으로 채웁니다.

```mermaid
flowchart TD
    IQ["FFT 입력 · 32-bit I/Q"] --> P["전력 계산 · I² + Q²"]
    P --> K["행 경계 확장 및 7행 라인 버퍼"]
    K --> S["열별 전력 합 · 보호 영역 합 · 중심 셀"]
    S --> W["13열 슬라이딩 윈도우"]
    W --> DEC{"중심 셀 전력이 임계값을 초과하는가?"}
    DEC -->|예| HIT["중심 셀 전력 하위 32비트"]
    DEC -->|아니요| ZERO["0"]
    HIT --> BUF["핑퐁 버퍼"]
    ZERO --> BUF
    BUF --> OUT["AXI DMA · S2MM"]
```

- **검출 기준** — 7행 × 13열의 91개 셀 중 중심 셀과 보호 영역 3행 × 5열을 제외한 76개 셀로 잡음을 추정합니다. 하드웨어는 나눗셈을 피하기 위해 `중심 셀 전력 × 76 > 훈련 셀 전력 합 × ALPHA_NUM`을 비교합니다.
- **경계 처리** — 프레임 시작 부분의 6개 행과 각 행의 첫 12개 열을 다시 사용해 가장자리에서도 같은 크기의 윈도우를 구성합니다.
- **정지 시 데이터 보존** — ILA에서 일부 단계의 valid 신호가 한 클럭 먼저 내려가며 데이터가 유실되는 현상을 확인했습니다. 공통 `pipeline_ce`로 앞단의 버퍼 접근, 포인터와 valid 갱신을 함께 제어하도록 변경했습니다.

<a id="results"></a>

## 검증 결과

### 128 × 256 데이터 200프레임 처리 시간

실시간 시연과 별도로 128 × 256 입력을 사용해 처리 시간을 비교했습니다. 아래 시간은 200프레임 전체의 측정값입니다. PC는 9세대 Intel Core i5 2.9 GHz, 보드는 Eclypse Z7을 사용했습니다. CFAR 단독 하드웨어 측정에는 DMA 전송이 포함됩니다.

| 처리 구간 | MATLAB | Zynq | MATLAB 시간 ÷ Zynq 시간 |
| --- | ---: | ---: | ---: |
| CA-CFAR 단독 | 84.577 ms | 56.260 ms | **1.50배** |
| FFT 및 CA-CFAR 전체 | 205.152 ms | 202.034 ms | **1.02배** |

CFAR 단독 실행 시간은 28.317 ms 줄었고 전체 경로에서는 3.118 ms 줄었습니다. 각 구간의 기여도는 개별 계측이 필요합니다.

### 오경보 확률

복소 백색 가우시안 잡음을 입력하고 경계 영역을 제외한 유효 셀에서 오검출 비율을 측정했습니다. 목표 오경보 확률은 10⁻⁶입니다.

| 실험 | MATLAB | 하드웨어 |
| --- | ---: | ---: |
| CA-CFAR 단독 | 1.3437 × 10⁻⁶ | 1.0078 × 10⁻⁶ |
| 전체 경로 | 1.343 × 10⁻⁶ | 1.0043 × 10⁻⁶ |

위 수치는 개발 당시 기록한 결과입니다. 희소한 오경보를 200프레임에서 추정했으므로 표의 작은 차이만으로 두 구현의 우열을 판단하기 어렵습니다.

**재현 전에 임계 계수를 확인하세요.** 공개된 [최상위 RTL](./cfar_full_chain_global_ce_top/cfar_full_chain_global_ce_top)의 기본값은 `ALPHA_NUM = 10`이고 [MATLAB](./matlab/project2_pfa_test)은 `CFAR_ALPHA = 15`입니다. 최상위 모듈은 이 값을 하위 판정부에 전달합니다. MATLAB을 기준으로 비교할 경우 Vivado의 실제 인스턴스에서도 15를 지정하고 합성 결과에 반영됐는지 확인하세요. 훈련 셀 76개와 독립 잡음을 가정하면 계수 15에서 이론값은 약 1.13 × 10⁻⁶입니다.

### CA-CFAR IP 구현 결과

| 클럭 | Slice LUT | FF | BRAM | DSP | Setup 여유 | Hold 여유 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 100 MHz | 8,182 | 19,456 | 3.5 | 2 | +0.015 ns | +0.023 ns |

<a id="setup"></a>

## 공개 코드와 검증 환경

위 실시간 시스템은 시연 구성을 설명합니다. 아래 파일은 CA-CFAR RTL과 MATLAB·Vitis 검증에 사용한 소스입니다. 실시간 시스템을 그대로 재현하려면 레이더 통신 및 좌표 출력 펌웨어와 Vivado 설계도 필요합니다.

| 위치 | 역할 |
| --- | --- |
| [cfar_full_chain_global_ce_top/](./cfar_full_chain_global_ce_top/) | 전력 계산, 라인 버퍼, 합산, 임계값 판정, DMA 출력에 사용하는 Verilog 모듈 6개 |
| [vitis_main](./vitis_main) · [tcp_perf_client.c](./tcp_perf_client.c) | FFT 및 CFAR 검증용 데이터 송수신과 DMA 제어 |
| [vitis_cfar_solo_test/](./vitis_cfar_solo_test/) | DMA0와 CFAR를 직접 연결하는 단독 시험용 Vitis 코드 |
| [matlab/project2_pfa_test](./matlab/project2_pfa_test) | 잡음 생성, TCP 송수신, 소프트웨어 기준 연산, 오경보 집계 |

### MATLAB·Vitis 검증 코드의 범위

공개된 검증 코드에서 MATLAB은 보드와 TCP로 시험 데이터를 주고받습니다. 이때 사용한 Vitis 프로그램과 위 실시간 시연 펌웨어는 데이터 경로와 DMA 구성이 다릅니다. CFAR 단독 검증에서는 하드웨어와 MATLAB 기준 연산에 동일한 FFT 결과를 넣어 비교합니다.

### MATLAB·Vitis 검증 환경 준비

1. Vivado에서 사용할 경로에 맞게 Zynq PS, AXI DMA 및 처리 IP를 연결합니다. 공개 저장소에는 전체 Vivado 프로젝트, 보드용 XSA와 비트스트림이 포함되어 있지 않습니다.
2. 확장자가 없는 RTL 파일은 `.v`, Vitis의 C 소스는 `.c`, MATLAB 스크립트는 `.m`으로 복사해 사용합니다. 선택한 경로의 Vitis 소스만 빌드하고 BSP의 lwIP, 타이머, DMA 주소 및 DDR 버퍼 범위를 확인합니다.
3. PC와 보드를 분리된 실험망에 연결합니다. MATLAB의 접속 대상 주소에 보드의 IP를 지정하고 검증용 TCP 포트 `5001`을 확인합니다. 보드 프로그램을 먼저 실행합니다.
4. MATLAB에서 `wgn`을 제공하는 Communications Toolbox를 준비합니다. 기본 시험은 수신 채널 1개, 128 × 256 셀, 200프레임입니다. 프레임마다 4바이트 인덱스와 32비트 복소 샘플 32,768개를 전송합니다.
5. 처리 결과를 받을 때 프레임 수와 배열 방향을 확인한 뒤, 같은 임계 계수와 유효 영역에서 소프트웨어와 하드웨어의 오검출 수를 비교합니다.

<details>
<summary>Vitis 2025.x 및 lwIP 환경 메모</summary>

기존 개발 환경은 Eclypse Z7의 Vitis TCP 예제와 lwIP 2.2.0을 사용했습니다. `MacConfig_SgmiiPcs` 링크 오류가 발생하면 BSP의 PHY 설정과 `xemacpsif_physpeed.c`를 확인하세요. 개발 당시 사용한 빈 함수는 특정 환경의 임시 조치로, 실제 PHY 설정이 필요한 환경에서는 정상적인 초기화를 건너뛸 수 있습니다.

</details>
