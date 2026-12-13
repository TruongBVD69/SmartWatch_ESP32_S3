# Chạy YouTube trên đồng hồ

1. Relay mặc định tìm từ khóa trên YouTube qua yt-dlp. Nếu muốn dùng YouTube
   Data API v3, bật API trong Google Cloud và đặt API key trong biến môi trường
   `YOUTUBE_DATA_API_KEY` trên máy chạy relay.
   [YouTube Data API](https://developers.google.com/youtube/data/reference/rest/v3/search/list)
2. Cài Python, Pillow (`python -m pip install Pillow`), FFmpeg, yt-dlp với EJS
   và Deno hoặc Node.js cho máy relay. Đặt
   `SMARTWATCH_YOUTUBE_RELAY_TOKEN` thành chuỗi ngẫu nhiên riêng có ít nhất 24 ký
   tự. Từ thư mục firmware chạy `python tools/youtube_relay.py`.
   [Thiết lập EJS cho yt-dlp](https://github.com/yt-dlp/yt-dlp/wiki/EJS)
3. Cấu hình reverse proxy HTTPS cho hai đường dẫn `/api/youtube/search` và
   `/api/youtube/stream` tới `127.0.0.1:8765`. Chuyển tiếp header Authorization,
   tắt buffering toàn bộ response và dùng chứng chỉ được bộ CA của ESP-IDF tin cậy.
4. Trong ESP-IDF Menuconfig, vào **SmartWatch YouTube relay** và điền URL HTTPS
   cùng token của relay. Build lại, nạp app và mở **Apps → YouTube** khi đồng hồ
   đã kết nối Wi-Fi. Nhập từ khóa rồi chạm một kết quả.

Danh sách hiển thị tiêu đề, tên kênh và thời lượng. Ảnh xem trước được tải sau
qua `/api/youtube/thumbnail`. Khi bắt đầu phát, đồng hồ cập nhật tổng thời
lượng từ nguồn video qua header `X-SmartWatch-Duration`.

Kéo thanh tiến độ rồi thả để mở luồng ở vị trí đã chọn. Hai nút tua chỉnh
30 giây mỗi lần. Nút **Tiết kiệm / Nét** đổi chất lượng hình và mở lại luồng ở
vị trí đang xem. Chế độ **Nét** dùng thêm băng thông và điều chỉnh mức nén JPEG
theo từng khung để giữ nhịp hình ổn định hơn.
Nếu HTTPS bị ngắt giữa video, đồng hồ thử nối lại từ gói đã nhận trọn vẹn
gần nhất, giữ nguyên các gói còn trong PSRAM và bỏ phần trùng khi nối lại.

Relay trả tối đa 40 video theo thứ tự YouTube trả về. Đồng hồ hiện 8 mục
mỗi lần và nối trang tiếp theo khi nhấn **Tải thêm**. Luồng có tiếng hỗ trợ
video đã đăng dài tối đa 12 giờ. Luồng HTTPS gửi các gói MJPEG 320 × 200 ở 20 FPS cùng
PCM mono 16 kHz. Đồng hồ đệm khoảng 2 giây nội dung khi bắt đầu phát và
1,5 giây sau khi tua. Khi thiếu dữ liệu, đồng hồ đợi khoảng 2 giây nội dung
để phát tiếp.
Khi cảnh nhiều chi tiết vượt giới hạn lưu lượng, relay có thể giữ nguyên tiếng
và bỏ qua một số khung JPEG. Đồng hồ giữ hình gần nhất qua những khoảng đó.
Luồng này không ghi thẻ microSD. Tính năng chuyển đổi của relay dành cho video
bạn có quyền tải xuống và phát theo điều khoản áp dụng.
[Điều khoản YouTube API](https://developers.google.com/youtube/terms/developer-policies/)
