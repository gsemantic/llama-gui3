<?php
// Дочерняя тема Test Theme
// Минимальный шаблон: наследуем index.php родителя, если он есть
echo '<!doctype html><html><head><title>' . esc_html( get_bloginfo( 'name' ) ) . '</title></head><body></body></html>';
