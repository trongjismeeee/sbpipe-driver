# sbpipe – character device kiểu pipe (Lập trình điều khiển thiết bị, UET-VNU 2026)

`sbpipe.ko` phát triển từ driver `simplebuf`: hai thiết bị `/dev/sbpipe0`, `/dev/sbpipe1`,
mỗi thiết bị có ring buffer riêng (`capacity` byte, mặc định 4096), mutex riêng và hai
wait queue riêng (`readq`, `writeq`).

## Cấu trúc thư mục

| File | Nội dung |
|---|---|
| `sbpipe.c` | Driver (bản đúng) |
| `sbpipe_nolock.c` | Bản **cố ý lỗi**: bỏ hết lock (`-DSBPIPE_NOLOCK`) |
| `sbpipe_sleeplock.c` | Bản **cố ý lỗi**: ngủ khi còn giữ mutex (`-DSBPIPE_SLEEP_LOCKED`) |
| `Kbuild`, `Makefile` | Biên dịch 3 module và chương trình test |
| `tests/sbtest.c` | Bộ test C + pthreads (T01–T16, gồm stress test T15) |
| `run_all.sh` | Một script chạy toàn bộ: build, nạp module, test, rmmod, dmesg (T00–T18) |
| `demo_buggy.sh` | Chạy test trên 2 bản lỗi, chứng minh bộ test phát hiện lỗi |
| `docs/qemu-logs/` | Log mẫu khi chạy thử trên kernel 7.0.0-48-generic (QEMU, 4 CPU) |

## Yêu cầu

Ubuntu x86-64, kernel 7.0, ≥ 2 CPU (khuyến nghị 4):

```sh
sudo apt install -y build-essential linux-headers-$(uname -r)
sudo apt install -y pahole     # tùy chọn: bỏ dòng "pahole version differs" của kbuild
```

## Biên dịch

```sh
make            # sbpipe.ko, sbpipe_nolock.ko, sbpipe_sleeplock.ko, tests/sbtest
```

Module được biên dịch với `W=1`, chương trình test với `-Wall -Wextra -Werror`;
không có cảnh báo nào của trình biên dịch. (Các dòng `warning: pahole version differs`
hay `Skipping BTF generation` là thông báo của kbuild về công cụ BTF, không phải cảnh báo
của mã nguồn; cài gói `pahole` để bỏ.)

## Nạp / gỡ module bằng tay

```sh
sudo insmod sbpipe.ko                 # hoặc: sudo insmod sbpipe.ko capacity=128
ls -l /dev/sbpipe*
cat /sys/module/sbpipe/parameters/capacity
echo hello | sudo tee /dev/sbpipe0 >/dev/null
sudo cat /dev/sbpipe0                 # in "hello" rồi trả về EOF
sudo rmmod sbpipe
```

## Chạy toàn bộ bộ test

```sh
sudo ./run_all.sh          # build lại + toàn bộ test, stress 60 s; mã thoát 0 = tất cả đạt
sudo ./run_all.sh -s 120   # stress test 120 s
sudo ./run_all.sh -q       # chạy nhanh, bỏ stress test
sudo ./demo_buggy.sh       # chứng minh test bắt được lỗi trên 2 bản driver cố ý sai
```

Log lưu trong `logs/`: `run-<giờ>.log` (toàn bộ output), `build-<giờ>.log`,
`dmesg-<giờ>.log` (dmesg từ lúc bắt đầu chạy), `buggy-<giờ>.log`.
Có thể chạy một test riêng: `sudo ./tests/sbtest T05 T11`, xem danh sách: `./tests/sbtest -l`.

## Danh sách test và yêu cầu tương ứng

| Test | Yêu cầu đặc tả | Kiểm tra |
|---|---|---|
| T00 | Nền tảng: biên dịch không cảnh báo | `make` không có `warning:`/`error:` |
| T01a, T01 | Cấu trúc 1–3 | 2 thiết bị tự tạo, cùng major động, minor 0/1, `capacity`=4096, chứa đúng `capacity` byte |
| T02 | Cấu trúc 3 | 2 thiết bị không chia sẻ dữ liệu/trạng thái |
| T03 | Cấu trúc 4 | `lseek`, `pread`, `pwrite` → `ESPIPE` |
| T04 | read có dữ liệu | trả tối đa số byte yêu cầu, byte cũ nhất trước, đã đọc thì bị xóa; vòng qua cuối ring |
| T05 | read buffer rỗng, còn writer | read ngủ, được đánh thức khi có dữ liệu |
| T06 | read buffer rỗng, không còn writer | trả 0; reader đang ngủ được đánh thức khi writer cuối đóng |
| T07 | write còn chỗ | lưu nhiều nhất có thể, trả số byte đã lưu |
| T08 | write buffer đầy | ngủ đến khi reader giải phóng chỗ |
| T09 | write ≤ 64 byte | lưu nguyên khối, không ghi một phần; 4 writer song song không bị xen kẽ |
| T10 | O_NONBLOCK | read rỗng / write đầy → `EAGAIN`, không ngủ |
| T11 | Tín hiệu khi đang ngủ | `EINTR` khi không có `SA_RESTART`; được khởi động lại khi có `SA_RESTART` (chứng tỏ `-ERESTARTSYS`) |
| T12 | Con trỏ user sai | `EFAULT`, buffer không đổi (cả con trỏ sai hẳn và vùng nhớ bị thủng giữa chừng) |
| T13 | poll | đọc được ⇔ có dữ liệu, ghi được ⇔ còn chỗ; poll đang chờ được đánh thức |
| T14 | rmmod | bị từ chối khi còn file mở; sau khi đóng gỡ sạch (/dev, /sys/class, /proc/devices) |
| T15 | Tính đúng đắn 1 | stress 4 ghi + 4 đọc ≥ 60 s, bản ghi 64 byte tự kiểm (magic, id, seq, checksum): không mất, không đọc 2 lần, không trộn |
| T16 | Tính đúng đắn 2 | khi một bên đang ngủ, bên kia (và poll, thiết bị kia) vẫn chạy được: không ngủ khi giữ lock |
| T17 | Tham số capacity | `capacity=128` chạy lại các test chức năng; `capacity<64` bị từ chối |
| T18 | Tính đúng đắn 3 | dmesg không có Oops/BUG/WARNING/"scheduling while atomic"... |

## Kết quả kiểm thử

Máy ảo VirtualBox, Ubuntu Server 26.04, kernel 7.0.0-48-generic, 4 CPU:

* `run_all.sh`: 20/20 test đạt (T00–T18). Stress test 60,1 s chuyển 5 196 600 bản ghi
  (332 582 400 byte ghi = 332 582 400 byte đọc): lost=0 duplicated=0 corrupted/mixed=0
  torn_reads=0 out_of_order=0 write_errors=0 hung_threads=0.
* `demo_buggy.sh`: `sbpipe_nolock` bị T09 và T15 phát hiện, `sbpipe_sleeplock` bị T05, T08 và
  T16 phát hiện.

`docs/qemu-logs/` chứa log của lần chạy thử trên cùng kernel bằng QEMU 4 CPU.

## Tác giả

trongjismeeee – bài tập lớn môn Lập trình điều khiển thiết bị, UET-VNU, học kỳ I 2026–2027.
