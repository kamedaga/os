// ELFをそのままユーザー空間へ渡し、ロード先や初期FDを起動側が決める。
export const service_image align(8) = @embedFile("service").*;
export const service_size: usize = service_image.len;
