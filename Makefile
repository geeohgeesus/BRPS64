.PHONY: test shell doctor

test:
	python3 -m unittest discover -s tests -v

doctor:
	python3 -m builder doctor

shell:
	python3 -m builder build --shell
