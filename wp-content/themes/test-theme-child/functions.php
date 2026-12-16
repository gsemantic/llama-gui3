<?php
// Дочерняя тема Test Theme
// Подключаем стиль родительской темы
add_action( 'wp_enqueue_scripts', function () {
    wp_enqueue_style(
        'test-theme-parent',
        get_template_directory_uri() . '/style.css',
        array(),
        wp_get_theme( 'test-theme' )->get( 'Version' )
    );
}, 10 );
